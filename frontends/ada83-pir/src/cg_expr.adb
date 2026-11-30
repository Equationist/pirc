-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Containers.Vectors;
with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr.Attr; use Cg_Expr.Attr;
with Cg_Expr.Call;
with Cg_Expr.Composite;

package body Cg_Expr is

   -- Format an Integer_64 immediate guaranteed to fit in Pir_Ty's verifier range (signed or unsigned).
   -- Preserves exact value whenever in range; otherwise wraps two's-complement to match trunc.<Pir_Ty>.
   function Format_Int_Imm_For_Pir (Val : Integer_64; Pir_Ty : String) return String is
   begin
      if Pir_Ty = "i32" then
         if Val >= -2_147_483_648 and then Val <= 4_294_967_295 then
            return Img (Long_Long_Integer (Val));
         end if;
         declare
            U : constant Unsigned_64 := Unsigned_64'Mod (Val) and 16#FFFF_FFFF#;
            I : constant Long_Long_Integer :=
              (if U >= 16#8000_0000# then Long_Long_Integer (U) - 16#1_0000_0000#
               else Long_Long_Integer (U));
         begin
            return Img (I);
         end;
      elsif Pir_Ty = "i16" then
         if Val >= -32_768 and then Val <= 65_535 then
            return Img (Long_Long_Integer (Val));
         end if;
         declare
            U : constant Unsigned_64 := Unsigned_64'Mod (Val) and 16#FFFF#;
            I : constant Long_Long_Integer :=
              (if U >= 16#8000# then Long_Long_Integer (U) - 16#1_0000#
               else Long_Long_Integer (U));
         begin
            return Img (I);
         end;
      elsif Pir_Ty = "i8" then
         if Val >= -128 and then Val <= 255 then
            return Img (Long_Long_Integer (Val));
         end if;
         declare
            U : constant Unsigned_64 := Unsigned_64'Mod (Val) and 16#FF#;
            I : constant Long_Long_Integer :=
              (if U >= 16#80# then Long_Long_Integer (U) - 256
               else Long_Long_Integer (U));
         begin
            return Img (I);
         end;
      end if;
      return Img (Long_Long_Integer (Val));
   end Format_Int_Imm_For_Pir;

   function Emit_Int_Const
     (Ctx    : in out Context;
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

   function Min_Signed_For_Pir (Pir_Ty : String) return Long_Long_Integer is
   begin
      if Pir_Ty = "i8" then return -128;
      elsif Pir_Ty = "i16" then return -32768;
      elsif Pir_Ty = "i32" then return -2147483648;
      else return Long_Long_Integer'First;
      end if;
   end Min_Signed_For_Pir;

   procedure Get_Pir_Int_Bounds
     (Pir_Ty      : String;
      Is_Unsigned : Boolean;
      Min_Val     : out Long_Long_Integer;
      Max_Val     : out Long_Long_Integer)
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
            Max_Val := Long_Long_Integer'Last;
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
            Max_Val := Long_Long_Integer'Last;
         end if;
      end if;
   end Get_Pir_Int_Bounds;

   function Emit_Fixed_Ticks_To_F64
     (Ctx     : in out Context;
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

   function Emit_Clamp_Alloc_Size_I64
     (Ctx       : in out Context;
      Bytes_Reg : String;
      Min_Align : Natural := 1;
      Prefix    : String := "al") return String
   is
      Nz  : constant String := Next_Reg (Ctx.E, Prefix & "nz");
      AlB : constant String := Next_Reg (Ctx.E, Prefix & "sz");
   begin
      Emit_Inst (Ctx.E, Nz & " = cmp_gt_s.i64 " & Bytes_Reg & ", 0");
      Emit_Inst (Ctx.E, AlB & " = select.i64 " & Nz & ", " & Bytes_Reg & ", " & Img (Natural'Max (1, Min_Align)));
      return AlB;
   end Emit_Clamp_Alloc_Size_I64;

   function Is_Named_No_Others_Agg (AN : TREE; Rem_D : Natural) return Boolean is
      Dim_Has_Named  : array (1 .. Max_Array_Dims) of Boolean := (others => False);
      Dim_Has_Others : array (1 .. Max_Array_Dims) of Boolean := (others => False);
      Max_D          : constant Natural := Natural'Min (Rem_D, Max_Array_Dims);

      procedure Scan (N : TREE; Cur_D : Natural) is
         U : TREE := N;
      begin
         if Cur_D > Max_D then
            return;
         end if;
         while not Is_Void_Tree (U) and then KIND (U) = DN_PARENTHESIZED loop
            U := D (AS_EXP, U);
         end loop;
         if Is_Void_Tree (U) or else KIND (U) /= DN_AGGREGATE then
            return;
         end if;
         declare
            AL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, U));
            IT : TREE;
         begin
            while not IS_EMPTY (AL) loop
               POP (AL, IT);
               if KIND (IT) in DN_ASSOC | DN_NAMED then
                  declare
                     CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, IT));
                     Ch : TREE;
                  begin
                     while not IS_EMPTY (CS) loop
                        POP (CS, Ch);
                        if KIND (Ch) = DN_CHOICE_OTHERS then
                           Dim_Has_Others (Cur_D) := True;
                        else
                           Dim_Has_Named (Cur_D) := True;
                        end if;
                     end loop;
                  end;
                  if Cur_D < Max_D then
                     Scan (D (AS_EXP, IT), Cur_D + 1);
                  end if;
               else
                  if Cur_D < Max_D then
                     Scan (IT, Cur_D + 1);
                  end if;
               end if;
            end loop;
         end;
      end Scan;
   begin
      if Is_Void_Tree (AN) or else KIND (AN) /= DN_AGGREGATE then
         return False;
      end if;
      Scan (AN, 1);
      for D_I in 1 .. Max_D loop
         if Dim_Has_Named (D_I) and then not Dim_Has_Others (D_I) then
            return True;
         end if;
      end loop;
      return False;
   end Is_Named_No_Others_Agg;

   function Emit_Alloc_Record_Rep_Copy
     (Ctx        : in out Context;
      Dst_T      : TREE;
      Src_Ptr    : String;
      Src_T      : TREE;
      Discs_Only : Boolean := False;
      Reg_Pfx    : String := "rc") return String
   is
      DTI : constant Type_Info := Get_Type_Info (Ctx, Subst_Base_Type (Ctx, Dst_T));
      Sz  : constant Natural := Natural'Max (1, DTI.Byte_Size);
      Al  : constant Natural := Natural'Max (1, DTI.Align);
      Buf : constant String := Next_Reg (Ctx.E, Reg_Pfx);
   begin
      Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [" & Img (Sz) & " x i8], align " & Img (Al));
      Emit_Record_Rep_Copy_Into (Ctx, Buf, Dst_T, Src_Ptr, Src_T, Discs_Only => Discs_Only);
      return Buf;
   end Emit_Alloc_Record_Rep_Copy;

   function Elem_Needs_Default_Init
     (Ctx    : Context;
      Elem_T : TREE;
      ETI    : Type_Info) return Boolean
   is
      RT : constant TREE := Subst_Resolve_Type (Ctx, Elem_T);
   begin
      return Is_Access_Type (RT)
        or else Is_Record_Type (RT)
        or else Is_Task_Type (RT)
        or else ETI.Kind in TK_Record | TK_Constrained_Array;
   end Elem_Needs_Default_Init;

   procedure Emit_Default_Init_Array_Loop
     (Ctx            : in out Context;
      Base_Ptr       : String;
      Count_I64      : String;
      Elem_T         : TREE;
      ETI            : Type_Info;
      Activate_Tasks : Boolean := False;
      Max_Align      : Natural := 8)
   is
      L_H : constant String := Next_Label (Ctx.E, "adi_h");
      L_B : constant String := Next_Label (Ctx.E, "adi_b");
      L_E : constant String := Next_Label (Ctx.E, "adi_e");
      IR  : constant String := Next_Reg (Ctx.E, "adi");
      Cnd : constant String := Next_Reg (Ctx.E, "adc");
      Nx  : constant String := Next_Reg (Ctx.E, "adn");
   begin
      Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
      Emit_Label (Ctx.E, L_H, IR & ": i64");
      Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & Count_I64);
      Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
      Emit_Label (Ctx.E, L_B);
      declare
         EP2 : constant String := Emit_Elem_Ptr (Ctx, ETI, Base_Ptr, IR);
      begin
         Emit_Default_Init (Ctx, EP2, Elem_T, Activate_Tasks => Activate_Tasks, Max_Align => Max_Align);
      end;
      Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
      Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
      Emit_Label (Ctx.E, L_E);
   end Emit_Default_Init_Array_Loop;

   function Emit_Widen_To_I64
     (Ctx      : in out Context;
      Val_Reg  : String;
      Pir_Ty   : String;
      Ada_Type : TREE) return String
   is
      Uns : constant Boolean := Is_Unsigned_Scalar (Subst_Resolve_Type (Ctx, Ada_Type), Pir_Ty);
   begin
      return Emit_Int_Convert (Ctx, Val_Reg, Pir_Ty, "i64", Is_Unsigned => Uns);
   end Emit_Widen_To_I64;

   function Emit_Int_Convert
     (Ctx         : in out Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String
   is
      FB : constant Natural := Int_Bits_Of_Pir (From_Ty);
      TB : constant Natural := Int_Bits_Of_Pir (To_Ty);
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
            Emit_Inst (Ctx.E, R & " = inttoptr.ptr " & Val_Reg);
            return R;
         end;
      elsif TB > FB then
         declare
            R : constant String := Next_Reg (Ctx.E, "ext");
            Op : constant String := (if Is_Unsigned then "zext." else "sext.");
         begin
            Emit_Inst (Ctx.E, R & " = " & Op & To_Ty & " " & Val_Reg);
            return R;
         end;
      else
         declare
            R : constant String := Next_Reg (Ctx.E, "tr");
         begin
            Emit_Inst (Ctx.E, R & " = trunc." & To_Ty & " " & Val_Reg);
            return R;
         end;
      end if;
   end Emit_Int_Convert;

   function Emit_Scalar_Coerce
     (Ctx         : in out Context;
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
            Emit_Inst (Ctx.E, R & " = fpext.f64 " & Val_Reg);
            return R;
         end;
      elsif To_Ty = "f32" and then From_Ty = "f64" then
         declare
            R : constant String := Next_Reg (Ctx.E, "ft");
         begin
            Emit_Inst (Ctx.E, R & " = fptrunc.f32 " & Val_Reg);
            return R;
         end;
      elsif (To_Ty = "f64" or else To_Ty = "f32") and then From_Ty /= "ptr" then
         declare
            R  : constant String := Next_Reg (Ctx.E, "i2f");
            Op : constant String := (if Is_Unsigned then "uitofp." else "sitofp.");
         begin
            Emit_Inst (Ctx.E, R & " = " & Op & To_Ty & " " & Val_Reg);
            return R;
         end;
      elsif (From_Ty = "f64" or else From_Ty = "f32") and then To_Ty /= "ptr" then
         declare
            F64        : Unbounded_String := To_Unbounded_String (Val_Reg);
            V64        : Unbounded_String;
            Chk        : constant String := (if Ctx.Enable_Checks then "1" else "0");
            MinB, MaxB : Long_Long_Integer;
         begin
            Get_Pir_Int_Bounds (To_Ty, Is_Unsigned, MinB, MaxB);
            if From_Ty = "f32" then
               declare
                  Ex : constant String := Next_Reg (Ctx.E, "f2ie");
               begin
                  Emit_Inst (Ctx.E, Ex & " = fpext.f64 " & Val_Reg);
                  F64 := To_Unbounded_String (Ex);
               end;
            end if;
            Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
              To_String (F64) & ", " & Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
            return Emit_Int_Convert (Ctx, To_String (V64), "i64", To_Ty);
         end;
      else
         return Emit_Int_Convert (Ctx, Val_Reg, From_Ty, To_Ty, Is_Unsigned => Is_Unsigned);
      end if;
   end Emit_Scalar_Coerce;

   function Emit_F64_To_Fixed_Ticks
     (Ctx     : in out Context;
      F_Reg   : String;
      F_Pir   : String;
      Fixed_T : TREE;
      Dst_Pir : String;
      Tag     : String := "") return String
   is
      F64        : Unbounded_String := To_Unbounded_String (F_Reg);
      Div        : constant String := Next_Reg (Ctx.E, "f2xd");
      V64        : Unbounded_String;
      Sm         : constant IEEE_Float_64 := Fixed_Small (Subst_Resolve_Type (Ctx, Fixed_T));
      Chk        : constant String := (if Ctx.Enable_Checks and then Tag'Length = 0 then "1" else "0");
      MinB, MaxB : Long_Long_Integer;
   begin
      Get_Pir_Int_Bounds (Dst_Pir, Is_Unsigned => False, Min_Val => MinB, Max_Val => MaxB);
      if F_Pir = "f32" then
         declare
            Ex : constant String := Next_Reg (Ctx.E, "f2xe");
         begin
            Emit_Inst (Ctx.E, Ex & " = fpext.f64 " & F_Reg);
            F64 := To_Unbounded_String (Ex);
         end;
      end if;
      Emit_Inst (Ctx.E, Div & " = fdiv.f64 " & To_String (F64) & ", " & Format_Float64 (Sm));
      if Tag'Length > 0 then
         -- Validate finite i64 range before rounding so out-of-range raises Tag (e.g. DATA_ERROR) instead of saturating
         declare
            Lo_C : constant String := Next_Reg (Ctx.E, "f2xl");
            Hi_C : constant String := Next_Reg (Ctx.E, "f2xh");
            C1   : constant String := Next_Reg (Ctx.E, "f2x1");
            C2   : constant String := Next_Reg (Ctx.E, "f2x2");
            InR  : constant String := Next_Reg (Ctx.E, "f2xi");
            Bad  : constant String := Next_Reg (Ctx.E, "f2xb");
         begin
            Emit_Inst (Ctx.E, Lo_C & " = const.f64 -9223372036854775808.0");
            Emit_Inst (Ctx.E, Hi_C & " = const.f64 9223372036854775808.0");
            Emit_Inst (Ctx.E, C1 & " = fcmp_oge.f64 " & Div & ", " & Lo_C);
            Emit_Inst (Ctx.E, C2 & " = fcmp_olt.f64 " & Div & ", " & Hi_C);
            Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
            Emit_Inst (Ctx.E, Bad & " = xor.i8 " & InR & ", 1");
            Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
         end;
         Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
           Div & ", -9223372036854775808, 9223372036854775807, 0", "i64", V64);
         if Dst_Pir /= "i64" then
            Emit_I64_Bounds_Check (Ctx, To_String (V64), Img (MinB), Img (MaxB), Tag => Tag);
         end if;
      else
         Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
           Div & ", " & Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
      end if;
      return Emit_Int_Convert (Ctx, To_String (V64), "i64", Dst_Pir);
   end Emit_F64_To_Fixed_Ticks;

   procedure Emit_Check_Fail_If (Ctx : in out Context; Cond_Reg : String; Tag : String := "") is
      Fail_L : constant String := Next_Label (Ctx.E, "chk_fail");
      Ok_L   : constant String := Next_Label (Ctx.E, "chk_ok");
   begin
      Emit_Term (Ctx.E, "br " & Cond_Reg & ", " & Fail_L & ", " & Ok_L);
      Emit_Label (Ctx.E, Fail_L);
      if Tag'Length > 0 then
         Emit_Raise_Tag (Ctx, Tag);
      else
         Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
      end if;
      Emit_Label (Ctx.E, Ok_L);
   end Emit_Check_Fail_If;

   procedure Emit_Always_Raise
     (Ctx    : in out Context;
      Tag    : String := "";
      Prefix : String := "unr")
   is
      Unr : constant String := Next_Label (Ctx.E, Prefix);
   begin
      if Tag'Length > 0 then
         Emit_Raise_Tag (Ctx, Tag);
      else
         Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
      end if;
      Emit_Label (Ctx.E, Unr);
   end Emit_Always_Raise;

   procedure Emit_I64_Bounds_Check
     (Ctx   : in out Context;
      V64   : String;
      Lo_64 : String;
      Hi_64 : String;
      Tag   : String := "")
   is
      C1  : constant String := Next_Reg (Ctx.E, "blo");
      C2  : constant String := Next_Reg (Ctx.E, "bhi");
      Bad : constant String := Next_Reg (Ctx.E, "bbad");
   begin
      Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & V64 & ", " & Lo_64);
      Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i64 " & V64 & ", " & Hi_64);
      Emit_Inst (Ctx.E, Bad & " = or.i8 " & C1 & ", " & C2);
      Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
   end Emit_I64_Bounds_Check;

   procedure Emit_Float_Bounds_Check
     (Ctx    : in out Context;
      Val_R  : String;
      Pir_Ty : String;
      Lo_R   : String;
      Hi_R   : String;
      Tag    : String := "")
   is
      C1  : constant String := Next_Reg (Ctx.E, "fblo");
      C2  : constant String := Next_Reg (Ctx.E, "fbhi");
      InR : constant String := Next_Reg (Ctx.E, "fbin");
      Bad : constant String := Next_Reg (Ctx.E, "fbbad");
   begin
      Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & Pir_Ty & " " & Val_R & ", " & Lo_R);
      Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & Pir_Ty & " " & Val_R & ", " & Hi_R);
      Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
      Emit_Inst (Ctx.E, Bad & " = xor.i8 " & InR & ", 1");
      Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
   end Emit_Float_Bounds_Check;

   procedure Emit_Dispatch_Variant_Part
     (Ctx       : in out Context;
      VP        : TREE;
      DV64      : String;
      Disc_Type : TREE;
      Prefix    : String)
   is
      VS : constant TREE := (if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART then D (AS_VARIANT_S, VP) else CONST_VOID);
   begin
      if Is_Void_Tree (VS) then
         return;
      end if;
      declare
         VL          : SEQ_TYPE := LIST (VS);
         VN          : TREE;
         L_End       : constant String := Next_Label (Ctx.E, Prefix & "_e");
         Saw_Others  : Boolean := False;
      begin
         while not IS_EMPTY (VL) loop
            POP (VL, VN);
            if KIND (VN) = DN_VARIANT then
               declare
                  Is_Ot : Boolean := False;
                  Cond  : constant String :=
                    Emit_Variant_Choice_Match (Ctx, DV64, Disc_Type, D (AS_CHOICE_S, VN), Is_Ot);
               begin
                  if Is_Ot then
                     On_Variant (Ctx, D (AS_COMP_LIST, VN));
                     Emit_Term (Ctx.E, "jmp " & L_End);
                     Saw_Others := True;
                     exit;
                  elsif Cond'Length > 0 then
                     declare
                        L_Hit : constant String := Next_Label (Ctx.E, Prefix & "_h");
                        L_Nxt : constant String := Next_Label (Ctx.E, Prefix & "_n");
                     begin
                        Emit_Term (Ctx.E, "br " & Cond & ", " & L_Hit & ", " & L_Nxt);
                        Emit_Label (Ctx.E, L_Hit);
                        On_Variant (Ctx, D (AS_COMP_LIST, VN));
                        Emit_Term (Ctx.E, "jmp " & L_End);
                        Emit_Label (Ctx.E, L_Nxt);
                     end;
                  end if;
               end;
            end if;
         end loop;
         if not Saw_Others then
            Emit_Term (Ctx.E, "jmp " & L_End);
         end if;
         Emit_Label (Ctx.E, L_End);
      end;
   end Emit_Dispatch_Variant_Part;

   function Try_Load_Saved_Expr
     (Ctx  : in out Context;
      Node : TREE;
      Res  : out Expr_Val) return Boolean
   is
      NK : Unsigned_32;
   begin
      if Is_Void_Tree (Node) then
         return False;
      end if;
      NK := Tree_Key (Node);
      if not Ctx.Saved_Expr_Vals.Contains (NK) then
         return False;
      end if;
      declare
         SE : constant Saved_Expr_Info := Ctx.Saved_Expr_Vals.Element (NK);
      begin
         if SE.Is_Global or else SE.Owner_Subp = Ctx.Cur_Subp_Key then
            Res.Kind     := EK_Scalar;
            Res.Reg      := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (SE.Ptr_Reg), To_String (SE.Pir_Type), SE.Align, SE.Is_Global));
            Res.Pir_Type := SE.Pir_Type;
            Res.Ada_Type := SE.Ada_Type;
            Res.Align    := SE.Align;
            return True;
         elsif SE.Cap_Slot > 0 and then SE.Owner_Subp /= 0 then
            declare
               UP : constant String := Emit_Captured_Slot_Ptr (Ctx, SE.Owner_Subp, SE.Cap_Slot);
            begin
               if UP /= "0" then
                  declare
                     LP : constant String := Next_Reg (Ctx.E, "ssup");
                     LV : constant String := Next_Reg (Ctx.E, "ssul");
                  begin
                     Emit_Inst (Ctx.E, LP & " = load.ptr " & UP & ", align 8");
                     Emit_Inst (Ctx.E, LV & " = load." & To_String (SE.Pir_Type) & " " & LP & ", align " & Img (Natural'Max (1, SE.Align)));
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (LV);
                     Res.Pir_Type := SE.Pir_Type;
                     Res.Ada_Type := SE.Ada_Type;
                     Res.Align    := SE.Align;
                     return True;
                  end;
               end if;
            end;
         end if;
      end;
      return False;
   end Try_Load_Saved_Expr;

   -- Helper: load a pre-evaluated scalar from a saved global or hoisted entry alloca
   function Load_Saved_Slot
     (Ctx     : in out Context;
      Ptr_Str : String;
      Pir_Ty  : String;
      Align   : Natural;
      Is_Glob : Boolean) return String
   is
      V : constant String := Next_Reg (Ctx.E, "svl");
   begin
      if Is_Glob then
         declare
            A : constant String := Next_Reg (Ctx.E, "sva");
         begin
            Emit_Inst (Ctx.E, A & " = addr " & Ptr_Str);
            Emit_Inst (Ctx.E, V & " = load." & Pir_Ty & " " & A & ", align " & Img (Natural'Max (1, Align)));
         end;
      else
         Emit_Inst (Ctx.E, V & " = load." & Pir_Ty & " " & Ptr_Str & ", align " & Img (Natural'Max (1, Align)));
      end if;
      return V;
   end Load_Saved_Slot;

   procedure Save_Scalar_Slot
     (Ctx         : in out Context;
      Val_Reg     : String;
      Pir_Ty      : String;
      Align       : Natural;
      Ptr_Out     : out Unbounded_String;
      Is_Glob_Out : out Boolean)
   is
      Al : constant Natural := Natural'Max (1, Align);
   begin
      if Ctx.Cur_Subp_Key = 0 then
         declare
            GSym : constant String := "@ada_sv_" & Img (Next_Sym_Id (Ctx.E));
            A    : constant String := Next_Reg (Ctx.E, "sva");
         begin
            Add_Global_Decl (Ctx.E, GSym, GSym & " = global " & Pir_Ty & " = zeroinit, align " & Img (Al));
            Emit_Inst (Ctx.E, A & " = addr " & GSym);
            Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Val_Reg & ", " & A & ", align " & Img (Al));
            Ptr_Out     := To_Unbounded_String (GSym);
            Is_Glob_Out := True;
         end;
      else
         declare
            Slot : constant String := Next_Reg (Ctx.E, "sv");
         begin
            Emit_Entry_Alloca (Ctx.E, Slot & " = alloca " & Pir_Ty & ", align " & Img (Al));
            Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Val_Reg & ", " & Slot & ", align " & Img (Al));
            Ptr_Out     := To_Unbounded_String (Slot);
            Is_Glob_Out := False;
         end;
      end if;
   end Save_Scalar_Slot;

   function Is_Predefined_Region_Name (Def : TREE) return Boolean is
      Cur : TREE := Def;
   begin
      for Hop in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         declare
            Reg : constant TREE :=
              (if KIND (Cur) in CLASS_DEF_NAME then D (XD_REGION, Cur) else CONST_VOID);
         begin
            if Is_Void_Tree (Reg) then
               declare
                  Nm : constant String := Sym_Name (Cur);
               begin
                  return Nm = "STANDARD" or else Nm = "SYSTEM" or else Nm = "TEXT_IO"
                    or else Nm = "CALENDAR" or else Nm = "IO_EXCEPTIONS"
                    or else Nm = "SEQUENTIAL_IO" or else Nm = "DIRECT_IO"
                    or else Nm = "LOW_LEVEL_IO" or else Nm = "UNCHECKED_CONVERSION"
                    or else Nm = "UNCHECKED_DEALLOCATION";
               end;
            end if;
            Cur := Reg;
         end;
      end loop;
      return False;
   end Is_Predefined_Region_Name;

   function Is_Named_Subtype_Node (Ctx : Context; TS : TREE) return Boolean is
      SN : constant TREE := (if not Is_Void_Tree (TS) then D (XD_SOURCE_NAME, TS) else CONST_VOID);
   begin
      return not Is_Void_Tree (SN) and then KIND (SN) in CLASS_TYPE_NAME
        and then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, SN)) = TS;
   end Is_Named_Subtype_Node;

   function Has_Dynamic_Scalar_Range (T : TREE) return Boolean is
      Rng : TREE;
   begin
      if Is_Void_Tree (T) or else KIND (T) not in DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED then
         return False;
      end if;
      Rng := D (SM_RANGE, T);
      if Is_Void_Tree (Rng) then
         return False;
      elsif KIND (Rng) = DN_RANGE_ATTRIBUTE then
         return True;
      elsif KIND (Rng) = DN_RANGE then
         return not (Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng)))
                     and then Has_Static_Val (Safe_SM_Value (D (AS_EXP2, Rng))));
      end if;
      return False;
   end Has_Dynamic_Scalar_Range;

   function Has_Dynamic_Rec_Discs (Ctx : Context; T : TREE) return Boolean is
      CS : TREE;
   begin
      if Is_Void_Tree (T) or else KIND (T) /= DN_CONSTRAINED_RECORD then
         return False;
      end if;
      CS := D (SM_NORMALIZED_DSCRMT_S, T);
      if Is_Void_Tree (CS) or else Expr_Has_Unbound_Discr (Ctx, CS) then
         return False;
      end if;
      declare
         CL : SEQ_TYPE := LIST (CS);
         It : TREE;
      begin
         while not IS_EMPTY (CL) loop
            POP (CL, It);
            if not Has_Static_Val (Safe_SM_Value (It)) then
               return True;
            end if;
         end loop;
      end;
      return False;
   end Has_Dynamic_Rec_Discs;

   procedure Save_Type_Range_Entry
     (Ctx        : in out Context;
      Type_Key   : Unsigned_32;
      Lo_Reg     : String;
      Hi_Reg     : String;
      Pir_Ty     : String;
      Align      : Natural;
      Export_Sym : String := "")
   is
      Al       : constant Natural := Natural'Max (1, Align);
      SR       : Saved_Range_Info;
      Tagged_K : constant Unsigned_32 := Inst_Tagged_Key (Type_Key, To_String (Ctx.Gen_Inst_Tag));
      Cap_K    : Unsigned_32 := Tagged_K;
   begin
      Save_Scalar_Slot (Ctx, Lo_Reg, Pir_Ty, Al, SR.Lo_Ptr, SR.Is_Global);
      Save_Scalar_Slot (Ctx, Hi_Reg, Pir_Ty, Al, SR.Hi_Ptr, SR.Is_Global);
      SR.Pir_Type   := To_Unbounded_String (Pir_Ty);
      SR.Align      := Al;
      SR.Owner_Subp := Ctx.Cur_Subp_Key;
      -- Export deterministic global [2 x Pir_Ty] for cross-CU library subtypes
      if SR.Is_Global and then Export_Sym'Length > 0 then
         declare
            GA : constant String := Next_Reg (Ctx.E, "srga");
            P0 : constant String := Next_Reg (Ctx.E, "srg0");
            P1 : constant String := Next_Reg (Ctx.E, "srg1");
         begin
            Add_Global_Decl (Ctx.E, Export_Sym,
              "export " & Export_Sym & " = global [2 x " & Pir_Ty & "] = zeroinit, align " & Img (Al));
            Emit_Inst (Ctx.E, GA & " = addr " & Export_Sym);
            Emit_Inst (Ctx.E, P0 & " = elem_ptr " & Pir_Ty & ", " & GA & ", 0");
            Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Lo_Reg & ", " & P0 & ", align " & Img (Al));
            Emit_Inst (Ctx.E, P1 & " = elem_ptr " & Pir_Ty & ", " & GA & ", 1");
            Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Hi_Reg & ", " & P1 & ", align " & Img (Al));
            SR.Ext_Pair_Sym := To_Unbounded_String (Export_Sym);
         end;
      end if;
      -- Capture local subtype bounds into enclosing subprogram's static-link frame (recursion & multi-inst safe!)
      if not Ctx.Vars.Contains (Cap_K) and then Ctx.Vars.Contains (Type_Key) then
         Cap_K := Type_Key;
      end if;
      if not SR.Is_Global
        and then Ctx.Cur_Subp_Key /= 0 and then Length (Ctx.Cur_Frame_Reg) > 0
        and then Ctx.Subps.Contains (Ctx.Cur_Subp_Key)
        and then Ctx.Vars.Contains (Cap_K)
        and then Ctx.Vars.Element (Cap_K).Owner_Subp = Ctx.Cur_Subp_Key
        and then Ctx.Vars.Element (Cap_K).Captured_Slot > 0
      then
         declare
            SI_F : constant Subp_Info := Ctx.Subps.Element (Ctx.Cur_Subp_Key);
            CS   : constant Natural := Ctx.Vars.Element (Cap_K).Captured_Slot;
            Pair : constant String := Next_Reg (Ctx.E, "srpr");
            P0   : constant String := Next_Reg (Ctx.E, "srp0");
            P1   : constant String := Next_Reg (Ctx.E, "srp1");
            FP_S : constant String := Next_Reg (Ctx.E, "srcf");
         begin
            Emit_Entry_Alloca (Ctx.E, Pair & " = alloca [2 x " & Pir_Ty & "], align " & Img (Al));
            Emit_Inst (Ctx.E, P0 & " = elem_ptr " & Pir_Ty & ", " & Pair & ", 0");
            Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Lo_Reg & ", " & P0 & ", align " & Img (Al));
            Emit_Inst (Ctx.E, P1 & " = elem_ptr " & Pir_Ty & ", " & Pair & ", 1");
            Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Hi_Reg & ", " & P1 & ", align " & Img (Al));
            Emit_Inst (Ctx.E, FP_S & " = field_ptr " & To_String (SI_F.Frame_Type) & ", " & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (CS));
            Emit_Inst (Ctx.E, "store.ptr " & Pair & ", " & FP_S & ", align 8");
            SR.Cap_Slot := CS;
         end;
      end if;
      Ctx.Saved_Type_Ranges.Include (Tagged_K, SR);
   end Save_Type_Range_Entry;

   function Fits_In_Pir_Ty
     (Val  : Integer_64;
      PT   : String;
      Is_U : Boolean) return Boolean
   is
   begin
      if PT = "i8" then
         return (if Is_U then Val >= 0 and then Val <= 255 else Val >= -128 and then Val <= 127);
      elsif PT = "i16" then
         return (if Is_U then Val >= 0 and then Val <= 65535 else Val >= -32768 and then Val <= 32767);
      elsif PT = "i32" then
         return (if Is_U then Val >= 0 and then Val <= 4294967295 else Val >= -2147483648 and then Val <= 2147483647);
      else
         return True;
      end if;
   end Fits_In_Pir_Ty;

   function Try_Lookup_Saved_Range
     (Ctx : Context;
      T   : TREE;
      SR  : out Saved_Range_Info) return Boolean
   is
      function Check_Raw_Key (K : Unsigned_32) return Boolean is
      begin
         if Ctx.Saved_Type_Ranges.Contains (K) then
            declare
               Cand : constant Saved_Range_Info := Ctx.Saved_Type_Ranges.Element (K);
            begin
               if Cand.Is_Global or else Cand.Owner_Subp = Ctx.Cur_Subp_Key
                 or else (Cand.Cap_Slot > 0 and then Cand.Owner_Subp /= 0)
               then
                  SR := Cand;
                  return True;
               end if;
            end;
         end if;
         return False;
      end Check_Raw_Key;

      function Check_Key (K : Unsigned_32) return Boolean is
         TK : constant Unsigned_32 := Inst_Tagged_Key (K, To_String (Ctx.Gen_Inst_Tag));
      begin
         if TK /= K and then Check_Raw_Key (TK) then
            return True;
         end if;
         return Check_Raw_Key (K);
      end Check_Key;
   begin
      if Is_Void_Tree (T) then
         return False;
      end if;
      if Check_Key (Tree_Key (T)) then
         return True;
      end if;
      declare
         RT : constant TREE := Subst_Resolve_Type (Ctx, T);
      begin
         if not Is_Void_Tree (RT) and then RT /= T then
            return Check_Key (Tree_Key (RT));
         end if;
      end;
      return False;
   end Try_Lookup_Saved_Range;

   function Try_Load_Saved_Range
     (Ctx    : in out Context;
      T      : TREE;
      Pir_Ty : out Unbounded_String;
      Lo_Reg : out Unbounded_String;
      Hi_Reg : out Unbounded_String) return Boolean
   is
      function Load_Ext_Pair (Sym : String; PT : String; Al : Natural) return Boolean is
         GA : constant String := Next_Reg (Ctx.E, "srxa");
         P0 : constant String := Next_Reg (Ctx.E, "srx0");
         P1 : constant String := Next_Reg (Ctx.E, "srx1");
         V0 : constant String := Next_Reg (Ctx.E, "srxl");
         V1 : constant String := Next_Reg (Ctx.E, "srxh");
      begin
         Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global [2 x " & PT & "], align " & Img (Al));
         Emit_Inst (Ctx.E, GA & " = addr " & Sym);
         Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PT & ", " & GA & ", 0");
         Emit_Inst (Ctx.E, V0 & " = load." & PT & " " & P0 & ", align " & Img (Al));
         Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PT & ", " & GA & ", 1");
         Emit_Inst (Ctx.E, V1 & " = load." & PT & " " & P1 & ", align " & Img (Al));
         Pir_Ty := To_Unbounded_String (PT);
         Lo_Reg := To_Unbounded_String (V0);
         Hi_Reg := To_Unbounded_String (V1);
         return True;
      end Load_Ext_Pair;

      function Check_Raw_Key (K : Unsigned_32) return Boolean is
      begin
         if Ctx.Saved_Type_Ranges.Contains (K) then
            declare
               Cand : constant Saved_Range_Info := Ctx.Saved_Type_Ranges.Element (K);
               PT   : constant String := To_String (Cand.Pir_Type);
               Al   : constant Natural := Natural'Max (1, Cand.Align);
            begin
               if Length (Cand.Ext_Pair_Sym) > 0 then
                  return Load_Ext_Pair (To_String (Cand.Ext_Pair_Sym), PT, Al);
               elsif Cand.Is_Global or else Cand.Owner_Subp = Ctx.Cur_Subp_Key then
                  Pir_Ty := Cand.Pir_Type;
                  Lo_Reg := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (Cand.Lo_Ptr), PT, Al, Cand.Is_Global));
                  Hi_Reg := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (Cand.Hi_Ptr), PT, Al, Cand.Is_Global));
                  return True;
               elsif Cand.Cap_Slot > 0 and then Cand.Owner_Subp /= 0 then
                  declare
                     FP : constant String := Emit_Captured_Slot_Ptr (Ctx, Cand.Owner_Subp, Cand.Cap_Slot);
                  begin
                     if FP /= "0" then
                        declare
                           Pair : constant String := Next_Reg (Ctx.E, "srlp");
                           P0   : constant String := Next_Reg (Ctx.E, "srl0");
                           P1   : constant String := Next_Reg (Ctx.E, "srl1");
                           V0   : constant String := Next_Reg (Ctx.E, "srlo");
                           V1   : constant String := Next_Reg (Ctx.E, "srhi");
                        begin
                           Emit_Inst (Ctx.E, Pair & " = load.ptr " & FP & ", align 8");
                           Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PT & ", " & Pair & ", 0");
                           Emit_Inst (Ctx.E, V0 & " = load." & PT & " " & P0 & ", align " & Img (Al));
                           Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PT & ", " & Pair & ", 1");
                           Emit_Inst (Ctx.E, V1 & " = load." & PT & " " & P1 & ", align " & Img (Al));
                           Pir_Ty := Cand.Pir_Type;
                           Lo_Reg := To_Unbounded_String (V0);
                           Hi_Reg := To_Unbounded_String (V1);
                           return True;
                        end;
                     end if;
                  end;
               end if;
            end;
         end if;
         return False;
      end Check_Raw_Key;

      function Check_Key (K : Unsigned_32) return Boolean is
         TK : constant Unsigned_32 := Inst_Tagged_Key (K, To_String (Ctx.Gen_Inst_Tag));
      begin
         if TK /= K and then Check_Raw_Key (TK) then
            return True;
         end if;
         return Check_Raw_Key (K);
      end Check_Key;
   begin
      Pir_Ty := Null_Unbounded_String;
      Lo_Reg := Null_Unbounded_String;
      Hi_Reg := Null_Unbounded_String;
      if Is_Void_Tree (T) then
         return False;
      end if;
      if Check_Key (Tree_Key (T)) then
         return True;
      end if;
      declare
         RT : constant TREE := Subst_Resolve_Type (Ctx, T);
      begin
         if not Is_Void_Tree (RT) and then RT /= T and then Check_Key (Tree_Key (RT)) then
            return True;
         end if;
         -- Cross-CU fallback: external library dynamic subtype bounds exported as @ada_sr__...
         if not Is_Void_Tree (RT) and then not Ctx.Elab_Active_Types.Contains (Tree_Key (RT)) then
            if Ctx.Ext_Type_Range_Syms.Contains (Tree_Key (RT)) then
               return Load_Ext_Pair (To_String (Ctx.Ext_Type_Range_Syms.Element (Tree_Key (RT))), "i64", 8);
            elsif Is_Named_Subtype_Node (Ctx, RT) and then Has_Dynamic_Scalar_Range (RT) then
               declare
                  SN : constant TREE := D (XD_SOURCE_NAME, RT);
               begin
                  if Is_Library_Level (SN) and then not Is_Predefined_Region_Name (SN) then
                     declare
                        TI : constant Type_Info := Get_Type_Info (Ctx, RT);
                        PT : constant String :=
                          (if KIND (RT) in DN_INTEGER | DN_ENUMERATION then "i64" else To_String (TI.Pir_Type));
                        Al : constant Natural :=
                          (if KIND (RT) in DN_INTEGER | DN_ENUMERATION then 8 else Natural'Max (1, TI.Align));
                     begin
                        return Load_Ext_Pair ("@ada_sr__" & Qualified_Ada_Name (SN), PT, Al);
                     end;
                  end if;
               end;
            end if;
         end if;
      end;
      return False;
   end Try_Load_Saved_Range;

   function Try_Load_Saved_Disc_I64
     (Ctx       : in out Context;
      Rec_Type  : TREE;
      Disc_Idx  : Positive;
      Disc_Type : TREE;
      Out_Reg   : out Unbounded_String) return Boolean
   is
      function Load_Ext_Disc (Sym : String) return Boolean is
         GA : constant String := Next_Reg (Ctx.E, "sdxa");
         EP : constant String := Next_Reg (Ctx.E, "sdxe");
         LV : constant String := Next_Reg (Ctx.E, "sdxv");
      begin
         Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global [8 x i64], align 8");
         Emit_Inst (Ctx.E, GA & " = addr " & Sym);
         Emit_Inst (Ctx.E, EP & " = elem_ptr i64, " & GA & ", " & Img (Disc_Idx - 1));
         Emit_Inst (Ctx.E, LV & " = load.i64 " & EP & ", align 8");
         Out_Reg := To_Unbounded_String (LV);
         return True;
      end Load_Ext_Disc;

      function Check_Raw_K (K : Unsigned_32) return Boolean is
      begin
         if not Ctx.Saved_Type_Discs.Contains (K) then
            return False;
         end if;
         declare
            SD : constant Saved_Disc_Info := Ctx.Saved_Type_Discs.Element (K);
            PT : constant String := To_String (SD.Pir_Types (Disc_Idx));
         begin
            if Length (SD.Ext_Arr_Sym) > 0 then
               return Load_Ext_Disc (To_String (SD.Ext_Arr_Sym));
            end if;
            if Disc_Idx > SD.Count then
               return False;
            end if;
            if SD.Is_Global or else SD.Owner_Subp = Ctx.Cur_Subp_Key then
               declare
                  LV : constant String := Load_Saved_Slot (Ctx, To_String (SD.Ptrs (Disc_Idx)), PT, SD.Aligns (Disc_Idx), SD.Is_Global);
               begin
                  Out_Reg := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, LV, PT, Disc_Type));
                  return True;
               end;
            elsif SD.Cap_Slot > 0 and then SD.Owner_Subp /= 0 then
               declare
                  FP : constant String := Emit_Captured_Slot_Ptr (Ctx, SD.Owner_Subp, SD.Cap_Slot);
               begin
                  if FP /= "0" then
                     declare
                        Arr : constant String := Next_Reg (Ctx.E, "sdlp");
                        EP  : constant String := Next_Reg (Ctx.E, "sdle");
                        LV  : constant String := Next_Reg (Ctx.E, "sdlv");
                     begin
                        Emit_Inst (Ctx.E, Arr & " = load.ptr " & FP & ", align 8");
                        Emit_Inst (Ctx.E, EP & " = elem_ptr i64, " & Arr & ", " & Img (Disc_Idx - 1));
                        Emit_Inst (Ctx.E, LV & " = load.i64 " & EP & ", align 8");
                        Out_Reg := To_Unbounded_String (LV);
                        return True;
                     end;
                  end if;
               end;
            end if;
         end;
         return False;
      end Check_Raw_K;

      function Check_K (K : Unsigned_32) return Boolean is
         TK : constant Unsigned_32 := Inst_Tagged_Key (K, To_String (Ctx.Gen_Inst_Tag));
      begin
         if TK /= K and then Check_Raw_K (TK) then
            return True;
         end if;
         return Check_Raw_K (K);
      end Check_K;
   begin
      Out_Reg := Null_Unbounded_String;
      if Is_Void_Tree (Rec_Type) or else Disc_Idx > 8 then
         return False;
      end if;
      if Check_K (Tree_Key (Rec_Type)) then
         return True;
      end if;
      declare
         RT : constant TREE := Subst_Resolve_Type (Ctx, Rec_Type);
      begin
         if not Is_Void_Tree (RT) and then RT /= Rec_Type and then Check_K (Tree_Key (RT)) then
            return True;
         end if;
         -- Cross-CU fallback: external library named constrained record subtype exported as @ada_sd__...
         if not Is_Void_Tree (RT) and then not Ctx.Elab_Active_Types.Contains (Tree_Key (RT))
           and then Is_Named_Subtype_Node (Ctx, RT) and then Has_Dynamic_Rec_Discs (Ctx, RT)
         then
            declare
               SN : constant TREE := D (XD_SOURCE_NAME, RT);
            begin
               if Is_Library_Level (SN) and then not Is_Predefined_Region_Name (SN) then
                  return Load_Ext_Disc ("@ada_sd__" & Qualified_Ada_Name (SN));
               end if;
            end;
         end if;
      end;
      return False;
   end Try_Load_Saved_Disc_I64;

   procedure Bind_Record_Discs_For_Component
     (Ctx      : in out Context;
      Rec_Ptr  : String;
      Rec_Type : TREE;
      Scope    : in out Temp_Var_Scope)
   is
      BT : constant TREE := Subst_Base_Type (Ctx, Rec_Type);
      DS : constant TREE := (if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then D (SM_DISCRIMINANT_S, BT) else CONST_VOID);
   begin
      if Is_Void_Tree (DS) or else Rec_Ptr'Length = 0 then
         return;
      end if;
      declare
         Dummy_TI : constant Type_Info := Get_Type_Info (Ctx, BT);
         pragma Unreferenced (Dummy_TI);
         DL : SEQ_TYPE := LIST (DS);
         DD : TREE;
      begin
         while not IS_EMPTY (DL) loop
            POP (DL, DD);
            if KIND (DD) = DN_DSCRMT_DECL then
               declare
                  NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                  DID : TREE;
               begin
                  while not IS_EMPTY (NS) loop
                     POP (NS, DID);
                     declare
                        Can_D : constant TREE := Canonical_Def (DID);
                        DK    : constant Unsigned_32 := Tree_Key (Can_D);
                        CK    : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, BT, Can_D);
                        DT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Can_D));
                        DTI   : constant Type_Info := Get_Type_Info (Ctx, DT);
                        VR    : Unbounded_String;
                        DV    : Var_Info;
                     begin
                        if Ctx.Fields.Contains (CK) then
                           declare
                              FE : constant Field_Entry := Ctx.Fields.Element (CK);
                           begin
                              if Uses_Bitfield_Access (Ctx, FE, DT) then
                                 VR := To_Unbounded_String (Emit_Bitfield_Load (Ctx, Rec_Ptr, FE, DT));
                              else
                                 declare
                                    BTI : constant Type_Info := Get_Type_Info (Ctx, BT);
                                    FP  : constant String := Next_Reg (Ctx.E, "bdc");
                                    LV  : constant String := Next_Reg (Ctx.E, "bdv");
                                 begin
                                    if FE.Has_Explicit_Offset then
                                       Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Rec_Ptr & ", " & Img (FE.Byte_Offset) & " [inbounds]");
                                    else
                                       Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (BTI.Pir_Type) & ", " & Rec_Ptr & ", " & Img (FE.Field_Idx));
                                    end if;
                                    Emit_Inst (Ctx.E, LV & " = load." & To_String (DTI.Pir_Type) & " " & FP &
                                      ", align " & Img (Natural'Max (1, Natural'Min (DTI.Align, (if FE.Has_Explicit_Offset then 1 else DTI.Align)))));
                                    VR := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, LV, To_String (DTI.Pir_Type), DT));
                                 end;
                              end if;
                              DV.Kind       := VK_Param_Val;
                              DV.Pir_Name   := VR;
                              DV.Pir_Type   := DTI.Pir_Type;
                              DV.Ada_Type   := DT;
                              DV.Align      := DTI.Align;
                              DV.Owner_Subp := Ctx.Cur_Subp_Key;
                              Bind_Temp_Var (Ctx, Scope, DK, DV);
                           end;
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end loop;
      end;
   end Bind_Record_Discs_For_Component;

   procedure Save_Obj_Per_Var_Constraints
     (Ctx        : in out Context;
      Obj_Id     : TREE;
      Obj_Type   : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Can_Id : constant TREE := Canonical_Def (Obj_Id);
      Key    : constant Unsigned_32 := Tree_Key (Can_Id);
      RT_O   : constant TREE := Subst_Resolve_Type (Ctx, Obj_Type);
      Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
      QName  : constant String := (if Is_Global and then Export_All and then Is_Library_Level (Can_Id)
                                   then Qualified_Ada_Name (Can_Id) else "");

      procedure Capture_Or_Export_SR
        (SR      : in out Saved_Range_Info;
         Cap_Tag : String;
         Exp_Sym : String)
      is
         PT : constant String := To_String (SR.Pir_Type);
         Al : constant Natural := Natural'Max (1, SR.Align);
         CK : constant Unsigned_32 := Inst_Tagged_Key (Key, Tag & Cap_Tag);
      begin
         if Is_Global and then Exp_Sym'Length > 0 then
            declare
               LoV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), PT, Al, True);
               HiV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), PT, Al, True);
               GA  : constant String := Next_Reg (Ctx.E, "vsrga");
               P0  : constant String := Next_Reg (Ctx.E, "vsrg0");
               P1  : constant String := Next_Reg (Ctx.E, "vsrg1");
            begin
               Add_Global_Decl (Ctx.E, Exp_Sym,
                 "export " & Exp_Sym & " = global [2 x " & PT & "] = zeroinit, align " & Img (Al));
               Emit_Inst (Ctx.E, GA & " = addr " & Exp_Sym);
               Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PT & ", " & GA & ", 0");
               Emit_Inst (Ctx.E, "store." & PT & " " & LoV & ", " & P0 & ", align " & Img (Al));
               Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PT & ", " & GA & ", 1");
               Emit_Inst (Ctx.E, "store." & PT & " " & HiV & ", " & P1 & ", align " & Img (Al));
               SR.Ext_Pair_Sym := To_Unbounded_String (Exp_Sym);
            end;
         elsif not SR.Is_Global and then Ctx.Cur_Subp_Key /= 0 and then Length (Ctx.Cur_Frame_Reg) > 0
           and then Ctx.Subps.Contains (Ctx.Cur_Subp_Key)
           and then Ctx.Vars.Contains (CK)
           and then Ctx.Vars.Element (CK).Owner_Subp = Ctx.Cur_Subp_Key
           and then Ctx.Vars.Element (CK).Captured_Slot > 0
         then
            declare
               SI_F : constant Subp_Info := Ctx.Subps.Element (Ctx.Cur_Subp_Key);
               CS   : constant Natural := Ctx.Vars.Element (CK).Captured_Slot;
               LoV  : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), PT, Al, False);
               HiV  : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), PT, Al, False);
               Pair : constant String := Next_Reg (Ctx.E, "vsrpr");
               P0   : constant String := Next_Reg (Ctx.E, "vsrp0");
               P1   : constant String := Next_Reg (Ctx.E, "vsrp1");
               FP_S : constant String := Next_Reg (Ctx.E, "vsrcf");
            begin
               Emit_Entry_Alloca (Ctx.E, Pair & " = alloca [2 x " & PT & "], align " & Img (Al));
               Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PT & ", " & Pair & ", 0");
               Emit_Inst (Ctx.E, "store." & PT & " " & LoV & ", " & P0 & ", align " & Img (Al));
               Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PT & ", " & Pair & ", 1");
               Emit_Inst (Ctx.E, "store." & PT & " " & HiV & ", " & P1 & ", align " & Img (Al));
               Emit_Inst (Ctx.E, FP_S & " = field_ptr " & To_String (SI_F.Frame_Type) & ", " & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (CS));
               Emit_Inst (Ctx.E, "store.ptr " & Pair & ", " & FP_S & ", align 8");
               SR.Cap_Slot := CS;
            end;
         end if;
      end Capture_Or_Export_SR;

      procedure Capture_Or_Export_SD
        (SD      : in out Saved_Disc_Info;
         Rec_T   : TREE;
         Exp_Sym : String)
      is
         BT : constant TREE := Subst_Base_Type (Ctx, Rec_T);
         DS : constant TREE := (if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then D (SM_DISCRIMINANT_S, BT) else CONST_VOID);
         DTs : Tree_Arr_8 := (others => CONST_VOID);
         DI_C : Natural := 0;
         CK  : constant Unsigned_32 := Inst_Tagged_Key (Key, Tag & "_vr");
      begin
         if not Is_Void_Tree (DS) then
            declare
               DL : SEQ_TYPE := LIST (DS);
               DD : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, DD);
                  if KIND (DD) = DN_DSCRMT_DECL then
                     declare
                        NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                        ID : TREE;
                     begin
                        while not IS_EMPTY (NS) loop
                           POP (NS, ID);
                           DI_C := DI_C + 1;
                           if DI_C <= 8 then DTs (DI_C) := Subst_Tree (Ctx, D (SM_OBJ_TYPE, ID)); end if;
                        end loop;
                     end;
                  end if;
               end loop;
            end;
         end if;
         if Is_Global and then Exp_Sym'Length > 0 then
            declare
               GA : constant String := Next_Reg (Ctx.E, "vsdga");
            begin
               Add_Global_Decl (Ctx.E, Exp_Sym, "export " & Exp_Sym & " = global [8 x i64] = zeroinit, align 8");
               Emit_Inst (Ctx.E, GA & " = addr " & Exp_Sym);
               for I in 1 .. SD.Count loop
                  declare
                     PT_I : constant String := To_String (SD.Pir_Types (I));
                     LV_I : constant String := Load_Saved_Slot (Ctx, To_String (SD.Ptrs (I)), PT_I, SD.Aligns (I), True);
                     W64  : constant String := Emit_Widen_To_I64 (Ctx, LV_I, PT_I, DTs (I));
                     EP_I : constant String := Next_Reg (Ctx.E, "vsdep");
                  begin
                     Emit_Inst (Ctx.E, EP_I & " = elem_ptr i64, " & GA & ", " & Img (I - 1));
                     Emit_Inst (Ctx.E, "store.i64 " & W64 & ", " & EP_I & ", align 8");
                  end;
               end loop;
               SD.Ext_Arr_Sym := To_Unbounded_String (Exp_Sym);
            end;
         elsif not SD.Is_Global and then Ctx.Cur_Subp_Key /= 0 and then Length (Ctx.Cur_Frame_Reg) > 0
           and then Ctx.Subps.Contains (Ctx.Cur_Subp_Key)
           and then Ctx.Vars.Contains (CK)
           and then Ctx.Vars.Element (CK).Owner_Subp = Ctx.Cur_Subp_Key
           and then Ctx.Vars.Element (CK).Captured_Slot > 0
         then
            declare
               SI_F : constant Subp_Info := Ctx.Subps.Element (Ctx.Cur_Subp_Key);
               CS   : constant Natural := Ctx.Vars.Element (CK).Captured_Slot;
               Arr  : constant String := Next_Reg (Ctx.E, "vsdar");
               FP_S : constant String := Next_Reg (Ctx.E, "vsdcf");
            begin
               Emit_Entry_Alloca (Ctx.E, Arr & " = alloca [8 x i64], align 8");
               for I in 1 .. SD.Count loop
                  declare
                     PT_I : constant String := To_String (SD.Pir_Types (I));
                     LV_I : constant String := Load_Saved_Slot (Ctx, To_String (SD.Ptrs (I)), PT_I, SD.Aligns (I), False);
                     W64  : constant String := Emit_Widen_To_I64 (Ctx, LV_I, PT_I, DTs (I));
                     EP_I : constant String := Next_Reg (Ctx.E, "vsdep");
                  begin
                     Emit_Inst (Ctx.E, EP_I & " = elem_ptr i64, " & Arr & ", " & Img (I - 1));
                     Emit_Inst (Ctx.E, "store.i64 " & W64 & ", " & EP_I & ", align 8");
                  end;
               end loop;
               Emit_Inst (Ctx.E, FP_S & " = field_ptr " & To_String (SI_F.Frame_Type) & ", " & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (CS));
               Emit_Inst (Ctx.E, "store.ptr " & Arr & ", " & FP_S & ", align 8");
               SD.Cap_Slot := CS;
            end;
         end if;
      end Capture_Or_Export_SD;
   begin
      if Is_Void_Tree (RT_O) then
         return;
      end if;
      declare
         RK : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (RT_O), Tag);
      begin
         if Ctx.Saved_Type_Ranges.Contains (RK) then
            declare
               SR : Saved_Range_Info := Ctx.Saved_Type_Ranges.Element (RK);
            begin
               Capture_Or_Export_SR (SR, "_vr", (if QName'Length > 0 then "@ada_vsr__" & QName else ""));
               Ctx.Saved_Var_Ranges.Include (Inst_Tagged_Key (Key, Tag), SR);
            end;
         elsif Ctx.Saved_Type_Discs.Contains (RK) then
            declare
               SD : Saved_Disc_Info := Ctx.Saved_Type_Discs.Element (RK);
            begin
               Capture_Or_Export_SD (SD, RT_O, (if QName'Length > 0 then "@ada_vsd__" & QName else ""));
               Ctx.Saved_Var_Discs.Include (Inst_Tagged_Key (Key, Tag), SD);
            end;
         elsif KIND (RT_O) = DN_CONSTRAINED_ACCESS then
            declare
               DT_O : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_O));
               DK_O : constant Unsigned_32 := (if not Is_Void_Tree (DT_O) then Inst_Tagged_Key (Tree_Key (DT_O), Tag) else 0);
            begin
               if not Is_Void_Tree (DT_O) then
                  if Ctx.Saved_Type_Discs.Contains (DK_O) then
                     declare
                        SD : Saved_Disc_Info := Ctx.Saved_Type_Discs.Element (DK_O);
                     begin
                        Capture_Or_Export_SD (SD, DT_O, (if QName'Length > 0 then "@ada_vsd__" & QName else ""));
                        Ctx.Saved_Var_Discs.Include (Inst_Tagged_Key (Key, Tag), SD);
                     end;
                  elsif Ctx.Saved_Type_Ranges.Contains (DK_O) then
                     declare
                        SR : Saved_Range_Info := Ctx.Saved_Type_Ranges.Element (DK_O);
                     begin
                        Capture_Or_Export_SR (SR, "_vr", (if QName'Length > 0 then "@ada_vsr__" & QName else ""));
                        Ctx.Saved_Var_Ranges.Include (Inst_Tagged_Key (Key, Tag), SR);
                     end;
                  elsif KIND (DT_O) = DN_CONSTRAINED_ARRAY then
                     declare
                        DTI : constant Type_Info := Get_Type_Info (Ctx, DT_O);
                     begin
                        for D_I in 1 .. Natural'Min (DTI.NDims, Max_Array_Dims) loop
                           if not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) and then not DTI.Dims (D_I).Is_Static then
                              declare
                                 IT_R : constant TREE := Subst_Resolve_Type (Ctx, DTI.Dims (D_I).Idx_Type);
                                 IK   : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (IT_R), Tag);
                              begin
                                 if Ctx.Saved_Type_Ranges.Contains (IK) then
                                    declare
                                       SR : Saved_Range_Info := Ctx.Saved_Type_Ranges.Element (IK);
                                    begin
                                       Capture_Or_Export_SR (SR, "_vd" & Img (D_I),
                                         (if QName'Length > 0 then "@ada_vsr__" & QName & "__d" & Img (D_I) else ""));
                                       Ctx.Saved_Var_Acc_Ranges.Include (Inst_Tagged_Key (Key, Tag & "_vd" & Img (D_I)), SR);
                                    end;
                                 end if;
                              end;
                           end if;
                        end loop;
                     end;
                  end if;
               end if;
            end;
         end if;
      end;
   end Save_Obj_Per_Var_Constraints;

   procedure Export_Inherited_Type_Constraints
     (Ctx    : in out Context;
      Dst_Id : TREE;
      Dst_T  : TREE)
   is
      Can_Id : constant TREE := Canonical_Def (Dst_Id);
      RT     : constant TREE := Subst_Resolve_Type (Ctx, Dst_T);
      Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
   begin
      if Is_Void_Tree (Can_Id) or else Is_Void_Tree (RT) or else not Is_Library_Level (Can_Id)
        or else Is_Predefined_Region_Name (Can_Id)
      then
         return;
      end if;
      declare
         K   : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (RT), Tag);
         QNm : constant String := Qualified_Ada_Name (Can_Id);
      begin
         if Ctx.Saved_Type_Ranges.Contains (K) and then Has_Dynamic_Scalar_Range (RT) then
            declare
               SR  : Saved_Range_Info := Ctx.Saved_Type_Ranges.Element (K);
               PT  : constant String := To_String (SR.Pir_Type);
               Al  : constant Natural := Natural'Max (1, SR.Align);
               Sym : constant String := "@ada_sr__" & QNm;
               LoV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), PT, Al, True);
               HiV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), PT, Al, True);
               GA  : constant String := Next_Reg (Ctx.E, "isga");
               P0  : constant String := Next_Reg (Ctx.E, "isg0");
               P1  : constant String := Next_Reg (Ctx.E, "isg1");
            begin
               if SR.Is_Global and then Length (SR.Ext_Pair_Sym) = 0 then
                  Add_Global_Decl (Ctx.E, Sym, "export " & Sym & " = global [2 x " & PT & "] = zeroinit, align " & Img (Al));
                  Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                  Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PT & ", " & GA & ", 0");
                  Emit_Inst (Ctx.E, "store." & PT & " " & LoV & ", " & P0 & ", align " & Img (Al));
                  Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PT & ", " & GA & ", 1");
                  Emit_Inst (Ctx.E, "store." & PT & " " & HiV & ", " & P1 & ", align " & Img (Al));
                  SR.Ext_Pair_Sym := To_Unbounded_String (Sym);
                  Ctx.Saved_Type_Ranges.Include (K, SR);
               end if;
            end;
         end if;
      end;
   end Export_Inherited_Type_Constraints;

   procedure Push_Var_Saved_Overlay
     (Ctx       : in out Context;
      Obj_Node  : TREE;
      Obj_Type  : TREE;
      Ov        : out Var_Saved_Overlay)
   is
      procedure Overlay_Range (TK : Unsigned_32; SR : Saved_Range_Info) is
      begin
         if Ov.Rng_Count < Max_Array_Dims then
            Ov.Rng_Count := Ov.Rng_Count + 1;
            Ov.Rngs (Ov.Rng_Count).Key := TK;
            if Ctx.Saved_Type_Ranges.Contains (TK) then
               Ov.Rngs (Ov.Rng_Count).Had_Orig := True;
               Ov.Rngs (Ov.Rng_Count).Orig     := Ctx.Saved_Type_Ranges.Element (TK);
            end if;
            Ctx.Saved_Type_Ranges.Include (TK, SR);
         end if;
      end Overlay_Range;

      procedure Overlay_Disc (DK : Unsigned_32; SD : Saved_Disc_Info) is
      begin
         Ov.Disc_Key := DK;
         if Ctx.Saved_Type_Discs.Contains (DK) then
            Ov.Had_Disc  := True;
            Ov.Orig_Disc := Ctx.Saved_Type_Discs.Element (DK);
         end if;
         Ctx.Saved_Type_Discs.Include (DK, SD);
      end Overlay_Disc;

      Cur_N : TREE := Obj_Node;
      OD    : TREE := CONST_VOID;
   begin
      Ov := (others => <>);
      if Is_Void_Tree (Cur_N) then
         return;
      end if;
      -- Follow object renamings (LRM 8.5(5)) and also support record component selections (X.S1, X.AR1, X.AA1)
      -- so multi-identifier record components keep distinct frozen constraints (LRM 3.7(2)).
      for Hop in 1 .. 8 loop
         exit when Is_Void_Tree (Cur_N);
         if KIND (Cur_N) = DN_SELECTED then
            declare
               Des_D : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_DESIGNATOR, Cur_N))));
            begin
               if not Is_Void_Tree (Des_D) and then KIND (Des_D) = DN_COMPONENT_ID then
                  OD := Des_D;
                  exit;
               end if;
            end;
         end if;
         exit when not Is_Non_Component_Object_Name (Ctx, Cur_N);
         OD := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Cur_N)));
         exit when Is_Void_Tree (OD);
         if KIND (OD) in DN_VARIABLE_ID | DN_CONSTANT_ID
           and then DB (SM_RENAMES_OBJ, OD)
           and then not Is_Void_Tree (D (SM_INIT_EXP, OD))
         then
            declare
               Tag_H : constant String := To_String (Ctx.Gen_Inst_Tag);
               RK_H  : constant Unsigned_32 := Tree_Key (OD);
               RK_T  : constant Unsigned_32 := Inst_Tagged_Key (RK_H, Tag_H);
            begin
               exit when Ctx.Saved_Var_Ranges.Contains (RK_T)
                 or else Ctx.Saved_Var_Ranges.Contains (RK_H)
                 or else Ctx.Saved_Var_Discs.Contains (RK_T)
                 or else Ctx.Saved_Var_Discs.Contains (RK_H)
                 or else Ctx.Saved_Var_Acc_Ranges.Contains (Inst_Tagged_Key (RK_H, Tag_H & "_vd1"))
                 or else Ctx.Saved_Var_Acc_Ranges.Contains (Inst_Tagged_Key (RK_H, "_vd1"));
            end;
            Cur_N := D (SM_INIT_EXP, OD);
         else
            exit;
         end if;
      end loop;
      if Is_Void_Tree (OD) or else KIND (OD) not in DN_VARIABLE_ID | DN_CONSTANT_ID | DN_COMPONENT_ID then
         return;
      end if;
      declare
         Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
         OK_Raw : constant Unsigned_32 := Tree_Key (OD);
         OK     : constant Unsigned_32 := Inst_Tagged_Key (OK_Raw, Tag);
         RT_A   : constant TREE := Subst_Resolve_Type (Ctx, (if not Is_Void_Tree (Obj_Type) then Obj_Type else D (SM_OBJ_TYPE, OD)));
         Eff_OK : constant Unsigned_32 := (if Ctx.Saved_Var_Ranges.Contains (OK) or else Ctx.Saved_Var_Discs.Contains (OK) then OK else OK_Raw);
      begin
         if Is_Void_Tree (RT_A) then
            return;
         end if;
         if Ctx.Saved_Var_Ranges.Contains (Eff_OK) then
            declare
               Tgt_T : constant TREE :=
                 (if KIND (RT_A) = DN_CONSTRAINED_ACCESS then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_A)) else RT_A);
            begin
               if not Is_Void_Tree (Tgt_T) then
                  Overlay_Range (Inst_Tagged_Key (Tree_Key (Tgt_T), Tag), Ctx.Saved_Var_Ranges.Element (Eff_OK));
               end if;
            end;
            return;
         elsif Ctx.Saved_Var_Discs.Contains (Eff_OK) then
            declare
               Tgt_T : constant TREE :=
                 (if KIND (RT_A) = DN_CONSTRAINED_ACCESS then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_A)) else RT_A);
            begin
               if not Is_Void_Tree (Tgt_T) then
                  Overlay_Disc (Inst_Tagged_Key (Tree_Key (Tgt_T), Tag), Ctx.Saved_Var_Discs.Element (Eff_OK));
               end if;
            end;
            return;
         elsif KIND (RT_A) = DN_CONSTRAINED_ACCESS then
            declare
               DT_A : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_A));
            begin
               if not Is_Void_Tree (DT_A) and then KIND (DT_A) = DN_CONSTRAINED_ARRAY then
                  declare
                     DTI : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                     Hit : Boolean := False;
                  begin
                     for D_I in 1 .. Natural'Min (DTI.NDims, Max_Array_Dims) loop
                        if not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) and then not DTI.Dims (D_I).Is_Static then
                           declare
                              IT_R : constant TREE := Subst_Resolve_Type (Ctx, DTI.Dims (D_I).Idx_Type);
                              VK1  : constant Unsigned_32 := Inst_Tagged_Key (OK_Raw, Tag & "_vd" & Img (D_I));
                              VK2  : constant Unsigned_32 := Inst_Tagged_Key (OK_Raw, "_vd" & Img (D_I));
                           begin
                              if Ctx.Saved_Var_Acc_Ranges.Contains (VK1) then
                                 Overlay_Range (Inst_Tagged_Key (Tree_Key (IT_R), Tag), Ctx.Saved_Var_Acc_Ranges.Element (VK1));
                                 Hit := True;
                              elsif Ctx.Saved_Var_Acc_Ranges.Contains (VK2) then
                                 Overlay_Range (Inst_Tagged_Key (Tree_Key (IT_R), Tag), Ctx.Saved_Var_Acc_Ranges.Element (VK2));
                                 Hit := True;
                              end if;
                           end;
                        end if;
                     end loop;
                     if Hit then
                        return;
                     end if;
                  end;
               end if;
            end;
         end if;

         -- Cross-CU external library object with inline dynamic constraint (@ada_vsr__ / @ada_vsd__)
         if not Ctx.Vars.Contains (OK_Raw) and then Is_Library_Level (OD) and then not Is_Predefined_Region_Name (OD) then
            declare
               Obj_OT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, OD));
               QNm    : constant String := Qualified_Ada_Name (OD);
            begin
               if not Is_Void_Tree (Obj_OT) and then not Is_Named_Subtype_Node (Ctx, Obj_OT) then
                  if Has_Dynamic_Scalar_Range (Obj_OT) then
                     declare
                        TI : constant Type_Info := Get_Type_Info (Ctx, Obj_OT);
                        SR : Saved_Range_Info;
                     begin
                        SR.Ext_Pair_Sym := To_Unbounded_String ("@ada_vsr__" & QNm);
                        SR.Pir_Type     := To_Unbounded_String ((if KIND (Obj_OT) in DN_INTEGER | DN_ENUMERATION then "i64" else To_String (TI.Pir_Type)));
                        SR.Align        := (if KIND (Obj_OT) in DN_INTEGER | DN_ENUMERATION then 8 else Natural'Max (1, TI.Align));
                        SR.Is_Global    := True;
                        Overlay_Range (Inst_Tagged_Key (Tree_Key (RT_A), Tag), SR);
                        if Tree_Key (Obj_OT) /= Tree_Key (RT_A) then
                           Overlay_Range (Inst_Tagged_Key (Tree_Key (Obj_OT), Tag), SR);
                        end if;
                     end;
                  elsif Has_Dynamic_Rec_Discs (Ctx, Obj_OT) then
                     declare
                        SD : Saved_Disc_Info;
                     begin
                        SD.Ext_Arr_Sym := To_Unbounded_String ("@ada_vsd__" & QNm);
                        SD.Is_Global   := True;
                        SD.Count       := 8;
                        Overlay_Disc (Inst_Tagged_Key (Tree_Key (RT_A), Tag), SD);
                     end;
                  elsif KIND (Obj_OT) = DN_CONSTRAINED_ACCESS then
                     declare
                        DT_O : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Obj_OT));
                     begin
                        if not Is_Void_Tree (DT_O) then
                           if Has_Dynamic_Rec_Discs (Ctx, DT_O) then
                              declare
                                 SD : Saved_Disc_Info;
                              begin
                                 SD.Ext_Arr_Sym := To_Unbounded_String ("@ada_vsd__" & QNm);
                                 SD.Is_Global   := True;
                                 SD.Count       := 8;
                                 Overlay_Disc (Inst_Tagged_Key (Tree_Key (DT_O), Tag), SD);
                              end;
                           elsif Has_Dynamic_Scalar_Range (DT_O) then
                              declare
                                 TI : constant Type_Info := Get_Type_Info (Ctx, DT_O);
                                 SR : Saved_Range_Info;
                              begin
                                 SR.Ext_Pair_Sym := To_Unbounded_String ("@ada_vsr__" & QNm);
                                 SR.Pir_Type     := To_Unbounded_String ((if KIND (DT_O) in DN_INTEGER | DN_ENUMERATION then "i64" else To_String (TI.Pir_Type)));
                                 SR.Align        := (if KIND (DT_O) in DN_INTEGER | DN_ENUMERATION then 8 else Natural'Max (1, TI.Align));
                                 SR.Is_Global    := True;
                                 Overlay_Range (Inst_Tagged_Key (Tree_Key (DT_O), Tag), SR);
                              end;
                           elsif KIND (DT_O) = DN_CONSTRAINED_ARRAY then
                              declare
                                 DTI : constant Type_Info := Get_Type_Info (Ctx, DT_O);
                              begin
                                 for D_I in 1 .. Natural'Min (DTI.NDims, Max_Array_Dims) loop
                                    if not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) and then not DTI.Dims (D_I).Is_Static then
                                       declare
                                          IT_R : constant TREE := Subst_Resolve_Type (Ctx, DTI.Dims (D_I).Idx_Type);
                                          SR   : Saved_Range_Info;
                                       begin
                                          SR.Ext_Pair_Sym := To_Unbounded_String ("@ada_vsr__" & QNm & "__d" & Img (D_I));
                                          SR.Pir_Type     := To_Unbounded_String ("i64");
                                          SR.Align        := 8;
                                          SR.Is_Global    := True;
                                          Overlay_Range (Inst_Tagged_Key (Tree_Key (IT_R), Tag), SR);
                                       end;
                                    end if;
                                 end loop;
                              end;
                           end if;
                        end if;
                     end;
                  end if;
               end if;
            end;
         end if;
      end;
   end Push_Var_Saved_Overlay;

   procedure Pop_Var_Saved_Overlay
     (Ctx : in out Context;
      Ov  : Var_Saved_Overlay)
   is
   begin
      for I in reverse 1 .. Ov.Rng_Count loop
         if Ov.Rngs (I).Had_Orig then
            Ctx.Saved_Type_Ranges.Include (Ov.Rngs (I).Key, Ov.Rngs (I).Orig);
         else
            Ctx.Saved_Type_Ranges.Exclude (Ov.Rngs (I).Key);
         end if;
      end loop;
      if Ov.Disc_Key /= 0 then
         if Ov.Had_Disc then
            Ctx.Saved_Type_Discs.Include (Ov.Disc_Key, Ov.Orig_Disc);
         else
            Ctx.Saved_Type_Discs.Exclude (Ov.Disc_Key);
         end if;
      end if;
   end Pop_Var_Saved_Overlay;

   procedure Emit_Range_Check
     (Ctx        : in out Context;
      Val_Reg    : String;
      Val_Pir_Ty : String;
      Sub_Type   : TREE;
      Tag        : String := "")
   is
      R  : constant TREE := Subst_Resolve_Type (Ctx, Sub_Type);
      St : Boolean;
      Lo, Hi : Integer_64;
   begin
      if not Ctx.Enable_Checks or else Is_Void_Tree (R) or else Val_Pir_Ty = "ptr" or else Is_Access_Type (R) then
         return;
      end if;
      -- Reuse pre-evaluated dynamic scalar bounds saved at subtype/object elaboration (c32001a, c32107a)
      declare
         SR_PT, LR0, HR0 : Unbounded_String;
      begin
         if Try_Load_Saved_Range (Ctx, R, SR_PT, LR0, HR0) then
            declare
               SR_U : constant Boolean := Is_Unsigned_Scalar (R, To_String (SR_PT));
            begin
               if Val_Pir_Ty = "f32" or else Val_Pir_Ty = "f64" then
                  declare
                     L_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (LR0), To_String (SR_PT), Val_Pir_Ty);
                     H_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (HR0), To_String (SR_PT), Val_Pir_Ty);
                  begin
                     Emit_Float_Bounds_Check (Ctx, Val_Reg, Val_Pir_Ty, L_R, H_R, Tag => Tag);
                  end;
               else
                  -- Compare discrete/fixed saved bounds in canonical signed i64 so wider bounds never truncate
                  declare
                     V64 : constant String := Emit_Int_Convert (Ctx, Val_Reg, Val_Pir_Ty, "i64",
                                              Is_Unsigned => Is_Unsigned_Scalar (R, Val_Pir_Ty));
                     L64 : constant String := Emit_Int_Convert (Ctx, To_String (LR0), To_String (SR_PT), "i64",
                                              Is_Unsigned => SR_U);
                     H64 : constant String := Emit_Int_Convert (Ctx, To_String (HR0), To_String (SR_PT), "i64",
                                              Is_Unsigned => SR_U);
                  begin
                     Emit_I64_Bounds_Check (Ctx, V64, L64, H64, Tag => Tag);
                  end;
               end if;
               return;
            end;
         end if;
      end;
      if KIND (R) = DN_FIXED then
         declare
            Rng : constant TREE := D (SM_RANGE, R);
            Sm  : constant IEEE_Float_64 := Fixed_Small (R);
         begin
            if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
               declare
                  E1 : constant TREE := D (AS_EXP1, Rng);
                  E2 : constant TREE := D (AS_EXP2, Rng);
                  V1 : constant TREE := Safe_SM_Value (E1);
                  V2 : constant TREE := Safe_SM_Value (E2);
                  V64 : constant String := Emit_Int_Convert (Ctx, Val_Reg, Val_Pir_Ty, "i64");
               begin
                  if Has_Static_Val (V1) and then Has_Static_Val (V2) and then Sm > 0.0 then
                     declare
                        I1, I2 : Integer_64;
                        O1, O2 : Boolean;
                     begin
                        Eval_Fixed_Ticks_Exact_Checked (V1, R, I1, O1, Force_64 => True);
                        Eval_Fixed_Ticks_Exact_Checked (V2, R, I2, O2, Force_64 => True);
                        if (O1 and then I1 = Integer_64'Last) or else (O2 and then I2 = Integer_64'First) then
                           Emit_Always_Raise (Ctx, Tag => Tag, Prefix => "fx_u");
                        elsif I1 > Integer_64'First or else I2 < Integer_64'Last then
                           Emit_I64_Bounds_Check (Ctx, V64, Img (Long_Long_Integer (I1)), Img (Long_Long_Integer (I2)), Tag => Tag);
                        end if;
                     end;
                  else
                     declare
                        EV1 : constant Expr_Val := Emit_Expr (Ctx, E1, R);
                        EV2 : constant Expr_Val := Emit_Expr (Ctx, E2, R);
                        L_R, H_R : Unbounded_String;
                     begin
                        if To_String (EV1.Pir_Type) = "f32" or else To_String (EV1.Pir_Type) = "f64" then
                           L_R := To_Unbounded_String (Emit_F64_To_Fixed_Ticks (Ctx, To_String (EV1.Reg), To_String (EV1.Pir_Type), R, "i64"));
                        else
                           L_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (EV1.Reg), To_String (EV1.Pir_Type), "i64"));
                        end if;
                        if To_String (EV2.Pir_Type) = "f32" or else To_String (EV2.Pir_Type) = "f64" then
                           H_R := To_Unbounded_String (Emit_F64_To_Fixed_Ticks (Ctx, To_String (EV2.Reg), To_String (EV2.Pir_Type), R, "i64"));
                        else
                           H_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (EV2.Reg), To_String (EV2.Pir_Type), "i64"));
                        end if;
                        Emit_I64_Bounds_Check (Ctx, V64, To_String (L_R), To_String (H_R), Tag => Tag);
                     end;
                  end if;
               end;
            end if;
         end;
         return;
      elsif KIND (R) = DN_FLOAT then
         declare
            Rng : constant TREE := D (SM_RANGE, R);
         begin
            if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
               declare
                  E1 : constant TREE := D (AS_EXP1, Rng);
                  E2 : constant TREE := D (AS_EXP2, Rng);
                  V1 : constant TREE := Safe_SM_Value (E1);
                  V2 : constant TREE := Safe_SM_Value (E2);
               begin
                  if Has_Static_Val (V1) and then Has_Static_Val (V2) then
                     declare
                        F32_Max : constant IEEE_Float_64 := 3.4028234663852886E+38;
                        F1_Raw  : constant IEEE_Float_64 := Eval_Float64 (V1);
                        F2_Raw  : constant IEEE_Float_64 := Eval_Float64 (V2);
                        -- P3-2.7: when checking f64 value against an f32 subtype, round static bounds to f32 first
                        -- so S(Long_Float(S'Last)) does not fail against f64(0.1) != f64(f32(0.1))!
                        F1  : constant IEEE_Float_64 :=
                          (if Scalar_Bits (R) <= 32 and then Val_Pir_Ty = "f64"
                             and then F1_Raw'Valid and then abs F1_Raw <= F32_Max
                           then IEEE_Float_64 (IEEE_Float_32 (F1_Raw)) else F1_Raw);
                        F2  : constant IEEE_Float_64 :=
                          (if Scalar_Bits (R) <= 32 and then Val_Pir_Ty = "f64"
                             and then F2_Raw'Valid and then abs F2_Raw <= F32_Max
                           then IEEE_Float_64 (IEEE_Float_32 (F2_Raw)) else F2_Raw);
                        L_C : constant String := Emit_Float_Const_Safe (Ctx, F1, Val_Pir_Ty, "fllc", Raise_On_Overflow => False);
                        H_C : constant String := Emit_Float_Const_Safe (Ctx, F2, Val_Pir_Ty, "flhc", Raise_On_Overflow => False);
                     begin
                        Emit_Float_Bounds_Check (Ctx, Val_Reg, Val_Pir_Ty, L_C, H_C, Tag => Tag);
                     end;
                  else
                     declare
                        EV1 : constant Expr_Val := Emit_Expr (Ctx, E1, R);
                        EV2 : constant Expr_Val := Emit_Expr (Ctx, E2, R);
                        L_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (EV1.Reg), To_String (EV1.Pir_Type), Val_Pir_Ty);
                        H_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (EV2.Reg), To_String (EV2.Pir_Type), Val_Pir_Ty);
                     begin
                        Emit_Float_Bounds_Check (Ctx, Val_Reg, Val_Pir_Ty, L_R, H_R, Tag => Tag);
                     end;
                  end if;
               end;
            end if;
         end;
         return;
      elsif not Is_Discrete_Type (R) then
         return;
      end if;
      Get_Discrete_Bounds (R, St, Lo, Hi);
      if not St then
         -- Dynamic range check if DN_RANGE exists
         if KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION then
            declare
               Rng : constant TREE := D (SM_RANGE, R);
            begin
               if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                  declare
                     E1  : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Rng));
                     E2  : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Rng));
                     V64 : constant String := Emit_Int_Convert (Ctx, Val_Reg, Val_Pir_Ty, "i64",
                                              Is_Unsigned => Is_Unsigned_Scalar (R, Val_Pir_Ty));
                     L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (E1.Reg), To_String (E1.Pir_Type), E1.Ada_Type);
                     H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (E2.Reg), To_String (E2.Pir_Type), E2.Ada_Type);
                  begin
                     Emit_I64_Bounds_Check (Ctx, V64, L64, H64, Tag => Tag);
                  end;
               elsif not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE_ATTRIBUTE then
                  declare
                     RT_U, Lo_U, Hi_U : Unbounded_String;
                  begin
                     Emit_Discrete_Range (Ctx, Rng, RT_U, Lo_U, Hi_U);
                     declare
                        RU  : constant Boolean := Is_Unsigned_Scalar (R, To_String (RT_U));
                        V64 : constant String := Emit_Int_Convert (Ctx, Val_Reg, Val_Pir_Ty, "i64",
                                                 Is_Unsigned => Is_Unsigned_Scalar (R, Val_Pir_Ty));
                        L64 : constant String := Emit_Int_Convert (Ctx, To_String (Lo_U), To_String (RT_U), "i64", Is_Unsigned => RU);
                        H64 : constant String := Emit_Int_Convert (Ctx, To_String (Hi_U), To_String (RT_U), "i64", Is_Unsigned => RU);
                        C1  : constant String := Next_Reg (Ctx.E, "rlo");
                        C2  : constant String := Next_Reg (Ctx.E, "rhi");
                        Bad : constant String := Next_Reg (Ctx.E, "rbad");
                     begin
                        Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & V64 & ", " & L64);
                        Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i64 " & V64 & ", " & H64);
                        Emit_Inst (Ctx.E, Bad & " = or.i8 " & C1 & ", " & C2);
                        Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
                     end;
                  end;
               end if;
            end;
         end if;
         return;
      end if;

      -- Skip tautological full-width checks (e.g. full Integer range on i32)
      declare
         Bits    : constant Natural := Int_Bits_Of_Pir (Val_Pir_Ty);
         Is_U    : constant Boolean := Is_Unsigned_Scalar (R, Val_Pir_Ty);
         Lt_Op   : constant String := (if Is_U then "cmp_lt_u." else "cmp_lt_s.");
         Gt_Op   : constant String := (if Is_U then "cmp_gt_u." else "cmp_gt_s.");
         Full_Lo : Integer_64;
         Full_Hi : Integer_64;
      begin
         if Is_U then
            case Bits is
               when 8  => Full_Lo := 0; Full_Hi := 255;
               when 16 => Full_Lo := 0; Full_Hi := 65535;
               when 32 => Full_Lo := 0; Full_Hi := 4294967295;
               when others => Full_Lo := 0; Full_Hi := Integer_64'Last;
            end case;
         else
            case Bits is
               when 8  => Full_Lo := -128; Full_Hi := 127;
               when 16 => Full_Lo := -32768; Full_Hi := 32767;
               when 32 => Full_Lo := -2147483648; Full_Hi := 2147483647;
               when others => Full_Lo := Integer_64'First; Full_Hi := Integer_64'Last;
            end case;
         end if;
         if Lo > Hi or else Lo > Full_Hi or else Hi < Full_Lo then
            -- Null range or completely disjoint from Val_Pir_Ty representable values: always fails!
            -- Use Emit_Check_Fail_If(1) so CFG stays valid without unreachable zero-predecessor blocks.
            declare
               Always_Bad : constant String := Next_Reg (Ctx.E, "rfail");
            begin
               Emit_Inst (Ctx.E, Always_Bad & " = const.i8 1");
               Emit_Check_Fail_If (Ctx, Always_Bad, Tag => Tag);
            end;
            return;
         end if;
         if Lo <= Full_Lo and then Hi >= Full_Hi then
            return;
         end if;
         declare
            Need_Lo : constant Boolean := Lo > Full_Lo;
            Need_Hi : constant Boolean := Hi < Full_Hi;
            C1, C2, Bad : Unbounded_String;
         begin
            if Need_Lo and then Need_Hi then
               C1  := To_Unbounded_String (Next_Reg (Ctx.E, "rlo"));
               C2  := To_Unbounded_String (Next_Reg (Ctx.E, "rhi"));
               Bad := To_Unbounded_String (Next_Reg (Ctx.E, "rbad"));
               Emit_Inst (Ctx.E, To_String (C1) & " = " & Lt_Op & Val_Pir_Ty & " " &
                 Val_Reg & ", " & Img (Long_Long_Integer (Lo)));
               Emit_Inst (Ctx.E, To_String (C2) & " = " & Gt_Op & Val_Pir_Ty & " " &
                 Val_Reg & ", " & Img (Long_Long_Integer (Hi)));
               Emit_Inst (Ctx.E, To_String (Bad) & " = or.i8 " & To_String (C1) & ", " & To_String (C2));
               Emit_Check_Fail_If (Ctx, To_String (Bad), Tag => Tag);
            elsif Need_Lo then
               C1 := To_Unbounded_String (Next_Reg (Ctx.E, "rlo"));
               Emit_Inst (Ctx.E, To_String (C1) & " = " & Lt_Op & Val_Pir_Ty & " " &
                 Val_Reg & ", " & Img (Long_Long_Integer (Lo)));
               Emit_Check_Fail_If (Ctx, To_String (C1), Tag => Tag);
            elsif Need_Hi then
               C2 := To_Unbounded_String (Next_Reg (Ctx.E, "rhi"));
               Emit_Inst (Ctx.E, To_String (C2) & " = " & Gt_Op & Val_Pir_Ty & " " &
                 Val_Reg & ", " & Img (Long_Long_Integer (Hi)));
               Emit_Check_Fail_If (Ctx, To_String (C2), Tag => Tag);
            end if;
         end;
      end;
   end Emit_Range_Check;

   procedure Get_Array_Dim_Bounds
     (Ctx       : in out Context;
      Arr       : Expr_Val;
      Dim       : Natural;
      First_Reg : out Unbounded_String;
      Last_Reg  : out Unbounded_String)
   is
   begin
      if Arr.Kind = EK_Slice and then Dim >= 1 and then Dim <= Arr.NDims then
         First_Reg := Arr.First_Regs (Dim);
         Last_Reg  := Arr.Last_Regs (Dim);
         return;
      end if;
      declare
         TI : constant Type_Info := Get_Type_Info (Ctx, Arr.Ada_Type);
      begin
         if Dim >= 1 and then Dim <= Arr.NDims and then Length (Arr.First_Regs (Dim)) > 0 then
            First_Reg := Arr.First_Regs (Dim);
            Last_Reg  := Arr.Last_Regs (Dim);
            return;
         elsif TI.Kind = TK_Constrained_Array and then Dim >= 1 and then Dim <= TI.NDims and then TI.Dims (Dim).Is_Static then
            First_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (Dim).First, "i64", "af"));
            Last_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (Dim).Last, "i64", "al"));
            return;
         elsif TI.Kind = TK_Constrained_Array and then Dim >= 1 and then Dim <= TI.NDims
           and then not Is_Void_Tree (TI.Dims (Dim).Idx_Type)
           and then not Expr_Has_Unbound_Discr (Ctx, TI.Dims (Dim).Idx_Type)
         then
            Emit_Index_Bounds (Ctx, TI.Dims (Dim).Idx_Type, First_Reg, Last_Reg);
            return;
         end if;
      end;
      declare
         RF : constant String := Next_Reg (Ctx.E, "af");
         RL : constant String := Next_Reg (Ctx.E, "al");
      begin
         Emit_Inst (Ctx.E, RF & " = const.i64 1");
         Emit_Inst (Ctx.E, RL & " = const.i64 0");
         First_Reg := To_Unbounded_String (RF);
         Last_Reg  := To_Unbounded_String (RL);
      end;
   end Get_Array_Dim_Bounds;

   function Resolve_Array_View (Ctx : in out Context; V : Expr_Val) return Array_View is
      TI  : constant Type_Info := Get_Type_Info (Ctx, V.Ada_Type);
      ETI : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
      ND  : constant Natural := Natural'Max (1, Natural'Min ((if V.NDims > 0 then V.NDims else TI.NDims), Max_Array_Dims));
      Res : Array_View;
   begin
      Res.Data_Ptr   := V.Reg;
      Res.Ada_Type   := V.Ada_Type;
      Res.Elem_Type  := TI.Elem_Type;
      Res.Elem_Size  := Elem_Storage_Size (ETI);
      Res.Elem_Align := Elem_Storage_Align (ETI);
      Res.NDims      := ND;
      for D_I in 1 .. ND loop
         Get_Array_Dim_Bounds (Ctx, V, D_I, Res.Firsts (D_I), Res.Lasts (D_I));
      end loop;
      return Res;
   end Resolve_Array_View;

   procedure Emit_Discrete_Range
     (Ctx      : in out Context;
      Rng_Node : TREE;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String)
   is
      K : constant NODE_NAME := KIND (Rng_Node);
   begin
      if K = DN_RANGE then
         declare
            T   : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Rng_Node));
            BT  : constant TREE := Subst_Base_Type (Ctx, T);
            TI  : constant Type_Info := Get_Type_Info (Ctx, T);
            V1  : constant TREE := Safe_SM_Value (D (AS_EXP1, Rng_Node));
            V2  : constant TREE := Safe_SM_Value (D (AS_EXP2, Rng_Node));
            StB : Boolean := False;
            BLo, BHi : Integer_64 := 0;
         begin
            if Ctx.Enable_Checks and then not Is_Void_Tree (BT) and then Is_Discrete_Type (BT) then
               Get_Discrete_Bounds (BT, StB, BLo, BHi);
               if StB then
                  for VN in 1 .. 2 loop
                     declare
                        SV  : constant TREE := (if VN = 1 then V1 else V2);
                        Val : Integer_64;
                        Ovf : Boolean;
                     begin
                        if Has_Static_Val (SV) then
                           Eval_Int64_Checked (SV, Val, Ovf);
                           if Ovf or else Val < BLo or else Val > BHi then
                              Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                              declare
                                 Unr : constant String := Next_Label (Ctx.E, "dro_u");
                              begin
                                 Emit_Label (Ctx.E, Unr);
                              end;
                           end if;
                        end if;
                     end;
                  end loop;
               end if;
            end if;
            declare
               E1   : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Rng_Node), T);
               E2   : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Rng_Node), T);
               P1   : constant String := To_String (E1.Pir_Type);
               P2   : constant String := To_String (E2.Pir_Type);
               T_PT : constant String := To_String (TI.Pir_Type);
            begin
               Pir_Ty := TI.Pir_Type;
               if Is_Fixed_Type (T) and then (P1 = "f32" or else P1 = "f64") then
                  Low_Reg := To_Unbounded_String (Emit_F64_To_Fixed_Ticks (Ctx, To_String (E1.Reg), P1, T, T_PT));
               elsif Is_Fixed_Type (T) or else T_PT = "f32" or else T_PT = "f64" then
                  Low_Reg := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E1.Reg), P1, T_PT,
                               Is_Unsigned => Is_Unsigned_Scalar (E1.Ada_Type, P1)));
               else
                  -- P6-W4.5: Preserve widened signed endpoints (e.g. U8 range -1 .. 5) instead of truncating to i8!
                  if Int_Bits_Of_Pir (P1) > Int_Bits_Of_Pir (T_PT)
                    or else Int_Bits_Of_Pir (P2) > Int_Bits_Of_Pir (T_PT)
                    or else (Is_Unsigned_Scalar (T, T_PT)
                             and then (not Is_Unsigned_Scalar (E1.Ada_Type, P1)
                                       or else not Is_Unsigned_Scalar (E2.Ada_Type, P2)))
                  then
                     Pir_Ty := To_Unbounded_String ("i64");
                  end if;
                  Low_Reg := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E1.Reg), P1, To_String (Pir_Ty),
                               Is_Unsigned => Is_Unsigned_Scalar (E1.Ada_Type, P1)));
               end if;
               if Is_Fixed_Type (T) and then (P2 = "f32" or else P2 = "f64") then
                  High_Reg := To_Unbounded_String (Emit_F64_To_Fixed_Ticks (Ctx, To_String (E2.Reg), P2, T, To_String (Pir_Ty)));
               else
                  High_Reg := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E2.Reg), P2, To_String (Pir_Ty),
                                Is_Unsigned => Is_Unsigned_Scalar (E2.Ada_Type, P2)));
               end if;
            end;
         end;
      elsif K = DN_DISCRETE_SUBTYPE then
         declare
            SI : constant TREE := D (AS_SUBTYPE_INDICATION, Rng_Node);

            procedure Emit_Discrete_Subtype_Bounds (Name_Node : TREE) is
               Def : constant TREE := Get_Name_Defn (Name_Node);
               TS  : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Def));
               RTS : constant TREE := Resolve_Type_Spec (TS);
               TI  : constant Type_Info := Get_Type_Info (Ctx, TS);
               St  : Boolean;
               Lo, Hi : Integer_64;
               SR_PT, SR_Lo, SR_Hi : Unbounded_String;
            begin
               Pir_Ty := TI.Pir_Type;
               if Try_Load_Saved_Range (Ctx, RTS, SR_PT, SR_Lo, SR_Hi) then
                  Pir_Ty   := SR_PT;
                  Low_Reg  := SR_Lo;
                  High_Reg := SR_Hi;
                  return;
               end if;
               Get_Discrete_Bounds (TS, St, Lo, Hi);
               if St then
                  declare
                     Is_U : constant Boolean := Is_Unsigned_Scalar (TS, To_String (Pir_Ty));
                  begin
                     if not Fits_In_Pir_Ty (Lo, To_String (Pir_Ty), Is_U)
                       or else not Fits_In_Pir_Ty (Hi, To_String (Pir_Ty), Is_U)
                     then
                        Pir_Ty := To_Unbounded_String ("i64");
                     end if;
                     Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, Lo, To_String (Pir_Ty), "lo"));
                     High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Hi, To_String (Pir_Ty), "hi"));
                  end;
               else
                  Emit_Discrete_Range (Ctx, D (SM_RANGE, RTS), Pir_Ty, Low_Reg, High_Reg);
               end if;
            end Emit_Discrete_Subtype_Bounds;
         begin
            if KIND (SI) = DN_SUBTYPE_INDICATION then
               declare
                  C : constant TREE := D (AS_CONSTRAINT, SI);
               begin
                  if not Is_Void_Tree (C) and then KIND (C) in DN_RANGE | DN_RANGE_ATTRIBUTE then
                     Emit_Discrete_Range (Ctx, C, Pir_Ty, Low_Reg, High_Reg);
                     if Ctx.Enable_Checks then
                        declare
                           Def    : constant TREE := Get_Name_Defn (D (AS_NAME, SI));
                           Mark_T : constant TREE :=
                             (if not Is_Void_Tree (Def) and then KIND (Def) in CLASS_TYPE_NAME
                              then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Def)) else CONST_VOID);
                        begin
                           if not Is_Void_Tree (Mark_T) and then Is_Discrete_Type (Mark_T) then
                              declare
                                 NE    : constant String := Next_Reg (Ctx.E, "dsne");
                                 L_C   : constant String := Next_Label (Ctx.E, "dsc");
                                 L_O   : constant String := Next_Label (Ctx.E, "dso");
                                 Le_Op : constant String :=
                                   (if Is_Unsigned_Scalar (Mark_T, To_String (Pir_Ty)) then "cmp_le_u." else "cmp_le_s.");
                              begin
                                 Emit_Inst (Ctx.E, NE & " = " & Le_Op & To_String (Pir_Ty) & " " & To_String (Low_Reg) & ", " & To_String (High_Reg));
                                 Emit_Term (Ctx.E, "br " & NE & ", " & L_C & ", " & L_O);
                                 Emit_Label (Ctx.E, L_C);
                                 Emit_Range_Check (Ctx, To_String (Low_Reg), To_String (Pir_Ty), Mark_T);
                                 Emit_Range_Check (Ctx, To_String (High_Reg), To_String (Pir_Ty), Mark_T);
                                 Emit_Term (Ctx.E, "jmp " & L_O);
                                 Emit_Label (Ctx.E, L_O);
                              end;
                           end if;
                        end;
                     end if;
                     return;
                  end if;
               end;
               Emit_Discrete_Subtype_Bounds (D (AS_NAME, SI));
            else
               Emit_Discrete_Subtype_Bounds (SI);
            end if;
         end;
      elsif K = DN_RANGE_ATTRIBUTE then
         declare
            Pfx : constant TREE := D (AS_NAME, Rng_Node);
            Dim : Natural := 1;
            Exp : constant TREE := D (AS_EXP, Rng_Node);
         begin
            if not Is_Void_Tree (Exp) and then Has_Static_Val (Safe_SM_Value (Exp)) then
               Dim := Natural (Eval_Int64 (Safe_SM_Value (Exp)));
            end if;
            -- Prefix can be an array object or an array type mark (including Pkg.Arr_Type)
            declare
               Pfx_Def : constant TREE :=
                 (if KIND (Pfx) in DN_USED_NAME_ID | DN_SELECTED then Get_Name_Defn (Pfx) else CONST_VOID);
            begin
            if not Is_Void_Tree (Pfx_Def) and then KIND (Pfx_Def) in CLASS_TYPE_NAME then
               declare
                  TS  : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Pfx_Def));
                  TI  : constant Type_Info := Get_Type_Info (Ctx, TS);
                  CDim : constant Natural := Natural'Max (1, Natural'Min (Dim, Natural'Max (1, TI.NDims)));
                  IT  : constant TREE := TI.Dims (CDim).Idx_Type;
                  ITI : constant Type_Info := Get_Type_Info (Ctx, IT);
                  SR_PT, SR_Lo, SR_Hi : Unbounded_String;
               begin
                  Pir_Ty := ITI.Pir_Type;
                  if TI.Dims (CDim).Is_Static then
                     declare
                        Is_U : constant Boolean := Is_Unsigned_Scalar (IT, To_String (Pir_Ty));
                     begin
                        if not Fits_In_Pir_Ty (TI.Dims (CDim).First, To_String (Pir_Ty), Is_U)
                          or else not Fits_In_Pir_Ty (TI.Dims (CDim).Last, To_String (Pir_Ty), Is_U)
                        then
                           Pir_Ty := To_Unbounded_String ("i64");
                        end if;
                        Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (CDim).First, To_String (Pir_Ty), "lo"));
                        High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (CDim).Last, To_String (Pir_Ty), "hi"));
                     end;
                  elsif Try_Load_Saved_Range (Ctx, IT, SR_PT, SR_Lo, SR_Hi) then
                     Pir_Ty   := SR_PT;
                     Low_Reg  := SR_Lo;
                     High_Reg := SR_Hi;
                  else
                     Emit_Discrete_Range (Ctx, D (SM_RANGE, Subst_Resolve_Type (Ctx, IT)), Pir_Ty, Low_Reg, High_Reg);
                  end if;
               end;
            else
               declare
                  Pfx_T : constant TREE := (if KIND (Pfx) in CLASS_EXP
                                            then Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx))
                                            else CONST_VOID);
                  Arr   : Expr_Val;
                  F32, L32 : Unbounded_String;
               begin
                  if not Is_Void_Tree (Pfx_T) and then Is_Access_Type (Pfx_T) then
                     declare
                        PV    : constant Expr_Val := Emit_Expr (Ctx, Pfx);
                        Des_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T));
                     begin
                        Emit_Null_Check (Ctx, To_String (PV.Reg));
                        if Is_Access_To_Uncon_Array (Ctx, Pfx_T) then
                           Emit_Unpack_Arr_Desc (Ctx, To_String (PV.Reg), Des_T, Arr);
                        else
                           Arr.Kind := EK_Addr; Arr.Reg := PV.Reg; Arr.Ada_Type := Des_T;
                        end if;
                     end;
                  else
                     Arr := Emit_LValue (Ctx, Pfx);
                  end if;
                  declare
                     TI   : constant Type_Info := Get_Type_Info (Ctx, Arr.Ada_Type);
                     CDim : constant Natural := Natural'Max (1, Natural'Min (Dim, Natural'Max (1, TI.NDims)));
                     IT   : constant TREE := TI.Dims (CDim).Idx_Type;
                     ITI  : constant Type_Info := Get_Type_Info (Ctx, IT);
                  begin
                     Get_Array_Dim_Bounds (Ctx, Arr, CDim, F32, L32);
                     -- Keep signed i64 bounds when index type is narrower so null-slice bounds (e.g. 0..-1 on U8) never wrap!
                     if Int_Bits_Of_Pir (To_String (ITI.Pir_Type)) < 64 then
                        Pir_Ty   := To_Unbounded_String ("i64");
                        Low_Reg  := F32;
                        High_Reg := L32;
                     else
                        Pir_Ty   := ITI.Pir_Type;
                        Low_Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F32), "i64", To_String (Pir_Ty)));
                        High_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L32), "i64", To_String (Pir_Ty)));
                     end if;
                  end;
               end;
            end if;
            end;
         end;
      else
         Pir_Ty   := To_Unbounded_String ("i32");
         Low_Reg  := To_Unbounded_String ("0");
         High_Reg := To_Unbounded_String ("0");
      end if;
   end Emit_Discrete_Range;

   procedure Emit_Index_Bounds
     (Ctx      : in out Context;
      Idx_Type : TREE;
      First_R  : out Unbounded_String;
      Last_R   : out Unbounded_String)
   is
      IT     : constant TREE := Subst_Resolve_Type (Ctx, Idx_Type);
      St     : Boolean := False;
      Lo, Hi : Integer_64 := 1;
   begin
      declare
         SR_PT, LR0, HR0 : Unbounded_String;
      begin
         if Try_Load_Saved_Range (Ctx, IT, SR_PT, LR0, HR0) then
            declare
               Is_U : constant Boolean := Is_Unsigned_Scalar (IT, To_String (SR_PT));
            begin
               First_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (LR0), To_String (SR_PT), "i64", Is_Unsigned => Is_U));
               Last_R  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (HR0), To_String (SR_PT), "i64", Is_Unsigned => Is_U));
               return;
            end;
         end if;
      end;
      if not Is_Void_Tree (IT) then
         Get_Discrete_Bounds (IT, St, Lo, Hi);
      end if;
      if St then
         First_R := To_Unbounded_String (Emit_Int_Const (Ctx, Lo, "i64", "ibf"));
         Last_R  := To_Unbounded_String (Emit_Int_Const (Ctx, Hi, "i64", "ibl"));
      elsif not Is_Void_Tree (IT) and then not Is_Void_Tree (D (SM_RANGE, IT)) then
         declare
            RT, RL, RH : Unbounded_String;
            Is_U : Boolean;
         begin
            Emit_Discrete_Range (Ctx, D (SM_RANGE, IT), RT, RL, RH);
            Is_U := Is_Unsigned_Scalar (IT, To_String (RT));
            First_R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RL), To_String (RT), "i64", Is_Unsigned => Is_U));
            Last_R  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RH), To_String (RT), "i64", Is_Unsigned => Is_U));
         end;
      else
         declare
            RF : constant String := Next_Reg (Ctx.E, "ibf");
            RL : constant String := Next_Reg (Ctx.E, "ibl");
         begin
            Emit_Inst (Ctx.E, RF & " = const.i64 1");
            Emit_Inst (Ctx.E, RL & " = const.i64 0");
            First_R := To_Unbounded_String (RF);
            Last_R  := To_Unbounded_String (RL);
         end;
      end if;
   end Emit_Index_Bounds;

   function Emit_Dim_Len_I64
     (Ctx      : in out Context;
      First_64 : String;
      Last_64  : String) return String
   is
      Ge  : constant String := Next_Reg (Ctx.E, "dlg");
      D64 : constant String := Next_Reg (Ctx.E, "dld");
      Sat : constant String := Next_Reg (Ctx.E, "dls");
      N64 : constant String := Next_Reg (Ctx.E, "dln");
      C64 : constant String := Next_Reg (Ctx.E, "dlc");
      Res : constant String := Next_Reg (Ctx.E, "dlr");
   begin
      Emit_Inst (Ctx.E, Ge  & " = cmp_ge_s.i64 " & Last_64 & ", " & First_64);
      Emit_Inst (Ctx.E, D64 & " = sub.i64 " & Last_64 & ", " & First_64);
      Emit_Inst (Ctx.E, Sat & " = cmp_ge_u.i64 " & D64 & ", 9223372036854775807");
      Emit_Inst (Ctx.E, N64 & " = add.i64 " & D64 & ", 1");
      Emit_Inst (Ctx.E, C64 & " = select.i64 " & Sat & ", 9223372036854775807, " & N64);
      Emit_Inst (Ctx.E, Res & " = select.i64 " & Ge & ", " & C64 & ", 0");
      return Res;
   end Emit_Dim_Len_I64;

   function Emit_Dim_Len_Checked_I64
     (Ctx      : in out Context;
      First_64 : String;
      Last_64  : String;
      Exc_Tag  : String := "") return String
   is
      Ge  : constant String := Next_Reg (Ctx.E, "dlcg");
      D64 : constant String := Next_Reg (Ctx.E, "dlcd");
      N64 : constant String := Next_Reg (Ctx.E, "dlcn");
      Res : constant String := Next_Reg (Ctx.E, "dlcr");
   begin
      Emit_Inst (Ctx.E, Ge  & " = cmp_ge_s.i64 " & Last_64 & ", " & First_64);
      Emit_Inst (Ctx.E, D64 & " = sub.i64 " & Last_64 & ", " & First_64);
      if Ctx.Enable_Checks then
         declare
            Ovf : constant String := Next_Reg (Ctx.E, "dlco");
            Bad : constant String := Next_Reg (Ctx.E, "dlcb");
         begin
            Emit_Inst (Ctx.E, Ovf & " = cmp_ge_u.i64 " & D64 & ", 9223372036854775807");
            Emit_Inst (Ctx.E, Bad & " = and.i8 " & Ge & ", " & Ovf);
            Emit_Check_Fail_If (Ctx, Bad, Tag => Exc_Tag);
         end;
      end if;
      Emit_Inst (Ctx.E, N64 & " = add.i64 " & D64 & ", 1");
      Emit_Inst (Ctx.E, Res & " = select.i64 " & Ge & ", " & N64 & ", 0");
      return Res;
   end Emit_Dim_Len_Checked_I64;

   function Emit_Range_End_Checked_I64
     (Ctx        : in out Context;
      Lo_64      : String;
      Count      : Integer_64;
      Hi_64      : String;
      Base_Idx_T : TREE) return String
   is
      En64 : constant String := Next_Reg (Ctx.E, "re64");
   begin
      if Count = 0 then
         -- LRM 4.2(4): null string/positional subaggregate raises CONSTRAINT_ERROR if Idx'First <= Base'First
         if Ctx.Enable_Checks and then not Is_Void_Tree (Base_Idx_T) then
            declare
               BT_St : Boolean := False;
               BT_Lo, BT_Hi : Integer_64 := 0;
            begin
               Get_Discrete_Bounds (Base_Type_Spec (Subst_Tree (Ctx, Base_Idx_T)), BT_St, BT_Lo, BT_Hi);
               if BT_St then
                  declare
                     Und : constant String := Next_Reg (Ctx.E, "reund");
                  begin
                     Emit_Inst (Ctx.E, Und & " = cmp_le_s.i64 " & Lo_64 & ", " & Img (Long_Long_Integer (BT_Lo)));
                     Emit_Check_Fail_If (Ctx, Und);
                  end;
               end if;
            end;
         end if;
         Emit_Inst (Ctx.E, En64 & " = sub.i64 " & Lo_64 & ", 1");
      else
         if Ctx.Enable_Checks then
            declare
               Ovf : constant String := Next_Reg (Ctx.E, "reov");
               Oob : constant String := Next_Reg (Ctx.E, "reoob");
               Bad : constant String := Next_Reg (Ctx.E, "rebad");
            begin
               Emit_Inst (Ctx.E, En64 & ", " & Ovf & " = add_ovf_s.i64 " & Lo_64 & ", " & Img (Long_Long_Integer (Count - 1)));
               Emit_Inst (Ctx.E, Oob & " = cmp_gt_s.i64 " & En64 & ", " & Hi_64);
               Emit_Inst (Ctx.E, Bad & " = or.i8 " & Ovf & ", " & Oob);
               Emit_Check_Fail_If (Ctx, Bad);
            end;
         else
            Emit_Inst (Ctx.E, En64 & " = add.i64 " & Lo_64 & ", " & Img (Long_Long_Integer (Count - 1)));
         end if;
      end if;
      return En64;
   end Emit_Range_End_Checked_I64;

   procedure Emit_Agg_Pass1_Bounds
     (Ctx          : in out Context;
      Agg_Node     : TREE;
      Tgt_TI       : Type_Info;
      Base_TI      : Type_Info;
      ND           : Natural;
      Firsts       : out Str_Array_4;
      Lasts        : out Str_Array_4;
      Rng_Keys     : in out U32_Vecs.Vector;
      Exp_Keys     : in out U32_Vecs.Vector;
      Others_Dims  : Bool_Array_4 := (others => False))
   is
      Cur_Agg : TREE := Agg_Node;
   begin
      for Dim_I in 1 .. ND loop
         if Others_Dims (Dim_I) and then Tgt_TI.Kind = TK_Constrained_Array and then Dim_I <= Tgt_TI.NDims then
            Emit_Index_Bounds (Ctx, Tgt_TI.Dims (Dim_I).Idx_Type, Firsts (Dim_I), Lasts (Dim_I));
            -- Advance Cur_Agg to first inner subaggregate so inner dimensions still compute bounds!
            if not Is_Void_Tree (Cur_Agg) and then KIND (Cur_Agg) = DN_AGGREGATE then
               declare
                  AL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Cur_Agg));
                  It : TREE;
               begin
                  Cur_Agg := CONST_VOID;
                  if not IS_EMPTY (AL) then
                     POP (AL, It);
                     Cur_Agg := (if KIND (It) in DN_ASSOC | DN_NAMED then D (AS_EXP, It) else It);
                  end if;
               end;
               while not Is_Void_Tree (Cur_Agg)
                 and then KIND (Cur_Agg) in DN_PARENTHESIZED | DN_QUALIFIED
               loop
                  Cur_Agg := D (AS_EXP, Cur_Agg);
               end loop;
            else
               Cur_Agg := CONST_VOID;
            end if;
         else
         declare
            Assocs  : SEQ_TYPE :=
              (if not Is_Void_Tree (Cur_Agg) and then KIND (Cur_Agg) = DN_AGGREGATE
               then LIST (D (AS_GENERAL_ASSOC_S, Cur_Agg)) else MAKE);
            Item    : TREE;
            Count   : Integer_64 := 0;
            Got_R   : Boolean := False;
            Has_NN  : Unbounded_String;
            Next_A  : TREE := CONST_VOID;
            Base_IT : constant TREE :=
              (if Dim_I <= Base_TI.NDims then Base_TI.Dims (Dim_I).Idx_Type else CONST_VOID);
         begin
            while not IS_EMPTY (Assocs) loop
               POP (Assocs, Item);
               if KIND (Item) = DN_ASSOC or else KIND (Item) = DN_NAMED then
                  if Is_Void_Tree (Next_A) then
                     Next_A := D (AS_EXP, Item);
                  end if;
                  declare
                     CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, Item));
                     Ch : TREE;
                  begin
                     while not IS_EMPTY (CS) loop
                        POP (CS, Ch);
                        if KIND (Ch) = DN_CHOICE_RANGE then
                           declare
                              RT, RL, RH : Unbounded_String;
                              L64, H64   : Unbounded_String;
                              SR         : Saved_Range_Info;
                              Cur_NN     : constant String := Next_Reg (Ctx.E, "acnn");
                           begin
                              Emit_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), RT, RL, RH);
                              L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RL), To_String (RT), Base_IT));
                              H64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RH), To_String (RT), Base_IT));
                              -- Cache Pass-1 choice range so Pass 2 does NOT re-evaluate side effects
                              Save_Scalar_Slot (Ctx, To_String (L64), "i64", 8, SR.Lo_Ptr, SR.Is_Global);
                              Save_Scalar_Slot (Ctx, To_String (H64), "i64", 8, SR.Hi_Ptr, SR.Is_Global);
                              SR.Pir_Type   := To_Unbounded_String ("i64");
                              SR.Align      := 8;
                              SR.Owner_Subp := Ctx.Cur_Subp_Key;
                              Ctx.Saved_Type_Ranges.Include (Tree_Key (Ch), SR);
                              Rng_Keys.Append (Tree_Key (Ch));
                              -- Check non-null choice range against BASE index subtype even if outer dim is null
                              if Ctx.Enable_Checks and then not Is_Void_Tree (Base_IT) then
                                 Emit_Non_Null_Index_Check (Ctx, To_String (L64), To_String (H64), Base_IT);
                              end if;
                              Emit_Inst (Ctx.E, Cur_NN & " = cmp_le_s.i64 " & To_String (L64) & ", " & To_String (H64));
                              if not Got_R then
                                 Firsts (Dim_I) := L64;
                                 Lasts (Dim_I)  := H64;
                                 Has_NN         := To_Unbounded_String (Cur_NN);
                                 Got_R          := True;
                              else
                                 -- LRM 4.3.2(4): null choice ranges do NOT expand aggregate bounds when non-null choices exist!
                                 declare
                                    Both_NN : constant String := Next_Reg (Ctx.E, "abnn");
                                    No_Old  : constant String := Next_Reg (Ctx.E, "anoo");
                                    Only_C  : constant String := Next_Reg (Ctx.E, "aocn");
                                    CL      : constant String := Next_Reg (Ctx.E, "amn");
                                    ML      : constant String := Next_Reg (Ctx.E, "alo");
                                    CH      : constant String := Next_Reg (Ctx.E, "amx");
                                    MH      : constant String := Next_Reg (Ctx.E, "ahi");
                                    LF_Tmp  : constant String := Next_Reg (Ctx.E, "alt");
                                    LH_Tmp  : constant String := Next_Reg (Ctx.E, "aht");
                                    New_F   : constant String := Next_Reg (Ctx.E, "anf");
                                    New_L   : constant String := Next_Reg (Ctx.E, "anl");
                                    New_NN  : constant String := Next_Reg (Ctx.E, "ann");
                                 begin
                                    Emit_Inst (Ctx.E, Both_NN & " = and.i8 " & To_String (Has_NN) & ", " & Cur_NN);
                                    Emit_Inst (Ctx.E, No_Old  & " = xor.i8 " & To_String (Has_NN) & ", 1");
                                    Emit_Inst (Ctx.E, Only_C  & " = and.i8 " & No_Old & ", " & Cur_NN);
                                    Emit_Inst (Ctx.E, CL & " = cmp_lt_s.i64 " & To_String (L64) & ", " & To_String (Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, ML & " = select.i64 " & CL & ", " & To_String (L64) & ", " & To_String (Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, CH & " = cmp_gt_s.i64 " & To_String (H64) & ", " & To_String (Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, MH & " = select.i64 " & CH & ", " & To_String (H64) & ", " & To_String (Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, LF_Tmp & " = select.i64 " & Only_C & ", " & To_String (L64) & ", " & To_String (Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, LH_Tmp & " = select.i64 " & Only_C & ", " & To_String (H64) & ", " & To_String (Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, New_F  & " = select.i64 " & Both_NN & ", " & ML & ", " & LF_Tmp);
                                    Emit_Inst (Ctx.E, New_L  & " = select.i64 " & Both_NN & ", " & MH & ", " & LH_Tmp);
                                    Emit_Inst (Ctx.E, New_NN & " = or.i8 " & To_String (Has_NN) & ", " & Cur_NN);
                                    Firsts (Dim_I) := To_Unbounded_String (New_F);
                                    Lasts (Dim_I)  := To_Unbounded_String (New_L);
                                    Has_NN         := To_Unbounded_String (New_NN);
                                 end;
                              end if;
                           end;
                        elsif KIND (Ch) = DN_CHOICE_EXP then
                           declare
                              ChE : constant TREE := D (AS_EXP, Ch);
                              CE  : constant Expr_Val := Emit_Expr (Ctx, ChE);
                              C64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (CE.Reg), To_String (CE.Pir_Type), CE.Ada_Type);
                              SE  : Saved_Expr_Info;
                              One : constant String := Next_Reg (Ctx.E, "ac1");
                           begin
                              if CE.Kind = EK_Scalar then
                                 Save_Scalar_Slot (Ctx, To_String (CE.Reg), To_String (CE.Pir_Type), CE.Align, SE.Ptr_Reg, SE.Is_Global);
                                 SE.Pir_Type   := CE.Pir_Type;
                                 SE.Ada_Type   := CE.Ada_Type;
                                 SE.Align      := CE.Align;
                                 SE.Owner_Subp := Ctx.Cur_Subp_Key;
                                 Ctx.Saved_Expr_Vals.Include (Tree_Key (ChE), SE);
                                 Exp_Keys.Append (Tree_Key (ChE));
                              end if;
                              if Ctx.Enable_Checks and then not Is_Void_Tree (Base_IT) then
                                 Emit_Range_Check (Ctx, C64, "i64", Base_IT);
                              end if;
                              Emit_Inst (Ctx.E, One & " = const.i8 1");
                              if not Got_R then
                                 Firsts (Dim_I) := To_Unbounded_String (C64);
                                 Lasts (Dim_I)  := To_Unbounded_String (C64);
                                 Has_NN         := To_Unbounded_String (One);
                                 Got_R          := True;
                              else
                                 declare
                                    CL    : constant String := Next_Reg (Ctx.E, "amn");
                                    ML    : constant String := Next_Reg (Ctx.E, "alo");
                                    CH    : constant String := Next_Reg (Ctx.E, "amx");
                                    MH    : constant String := Next_Reg (Ctx.E, "ahi");
                                    New_F : constant String := Next_Reg (Ctx.E, "anf");
                                    New_L : constant String := Next_Reg (Ctx.E, "anl");
                                 begin
                                    Emit_Inst (Ctx.E, CL & " = cmp_lt_s.i64 " & C64 & ", " & To_String (Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, ML & " = select.i64 " & CL & ", " & C64 & ", " & To_String (Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, CH & " = cmp_gt_s.i64 " & C64 & ", " & To_String (Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, MH & " = select.i64 " & CH & ", " & C64 & ", " & To_String (Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, New_F & " = select.i64 " & To_String (Has_NN) & ", " & ML & ", " & C64);
                                    Emit_Inst (Ctx.E, New_L & " = select.i64 " & To_String (Has_NN) & ", " & MH & ", " & C64);
                                    Firsts (Dim_I) := To_Unbounded_String (New_F);
                                    Lasts (Dim_I)  := To_Unbounded_String (New_L);
                                    Has_NN         := To_Unbounded_String (One);
                                 end;
                              end if;
                           end;
                        end if;
                     end loop;
                  end;
               else
                  if Is_Void_Tree (Next_A) then
                     Next_A := Item;
                  end if;
                  Count := Count + 1;
               end if;
            end loop;
            if not Got_R then
               if not Is_Void_Tree (Cur_Agg) and then KIND (Cur_Agg) = DN_STRING_LITERAL then
                  Count := Integer_64 (Decode_Ada_String_Lit (Sym_Name (Cur_Agg))'Length);
               end if;
               declare
                  Idx_Lo_R, Idx_Hi_R : Unbounded_String;
                  Idx_T : constant TREE :=
                    (if Dim_I <= Tgt_TI.NDims then Tgt_TI.Dims (Dim_I).Idx_Type else Base_IT);
                  En64  : Unbounded_String;
               begin
                  Emit_Index_Bounds (Ctx, Idx_T, Idx_Lo_R, Idx_Hi_R);
                  En64 := To_Unbounded_String (Emit_Range_End_Checked_I64 (Ctx, To_String (Idx_Lo_R), Count, To_String (Idx_Hi_R), Idx_T));
                  Firsts (Dim_I) := Idx_Lo_R;
                  Lasts (Dim_I)  := En64;
               end;
            end if;
            Cur_Agg := Next_A;
            while not Is_Void_Tree (Cur_Agg)
              and then (KIND (Cur_Agg) = DN_PARENTHESIZED or else KIND (Cur_Agg) = DN_QUALIFIED)
            loop
               Cur_Agg := D (AS_EXP, Cur_Agg);
            end loop;
         end;
         end if;
      end loop;

      -- LRM 4.3.2(8): Step 1 must evaluate ALL choices of ALL subaggregates before Step 2 evaluates any component expr!
      if ND > 1 then
         declare
            procedure Pre_Eval_Subagg_Choices (AN : TREE; Cur_D : Natural) is
               U : TREE := AN;
            begin
               if Cur_D > ND then
                  return;
               end if;
               while not Is_Void_Tree (U) and then KIND (U) in DN_PARENTHESIZED | DN_QUALIFIED loop
                  U := D (AS_EXP, U);
               end loop;
               if Is_Void_Tree (U) or else KIND (U) /= DN_AGGREGATE then
                  return;
               end if;
               declare
                  AL     : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, U));
                  Item_S : TREE;
                  B_IT   : constant TREE :=
                    (if Cur_D <= Base_TI.NDims then Base_TI.Dims (Cur_D).Idx_Type else CONST_VOID);
               begin
                  while not IS_EMPTY (AL) loop
                     POP (AL, Item_S);
                     if KIND (Item_S) in DN_ASSOC | DN_NAMED then
                        declare
                           CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, Item_S));
                           Ch : TREE;
                        begin
                           while not IS_EMPTY (CS) loop
                              POP (CS, Ch);
                              if KIND (Ch) = DN_CHOICE_RANGE
                                and then not Ctx.Saved_Type_Ranges.Contains (Tree_Key (Ch))
                              then
                                 declare
                                    RT, RL, RH : Unbounded_String;
                                    L64, H64   : Unbounded_String;
                                    SR         : Saved_Range_Info;
                                 begin
                                    Emit_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), RT, RL, RH);
                                    L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RL), To_String (RT), B_IT));
                                    H64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RH), To_String (RT), B_IT));
                                    Save_Scalar_Slot (Ctx, To_String (L64), "i64", 8, SR.Lo_Ptr, SR.Is_Global);
                                    Save_Scalar_Slot (Ctx, To_String (H64), "i64", 8, SR.Hi_Ptr, SR.Is_Global);
                                    SR.Pir_Type   := To_Unbounded_String ("i64");
                                    SR.Align      := 8;
                                    SR.Owner_Subp := Ctx.Cur_Subp_Key;
                                    Ctx.Saved_Type_Ranges.Include (Tree_Key (Ch), SR);
                                    Rng_Keys.Append (Tree_Key (Ch));
                                 end;
                              elsif KIND (Ch) = DN_CHOICE_EXP then
                                 declare
                                    ChE : constant TREE := D (AS_EXP, Ch);
                                 begin
                                    if not Is_Void_Tree (ChE) and then not Ctx.Saved_Expr_Vals.Contains (Tree_Key (ChE)) then
                                       declare
                                          CE : constant Expr_Val := Emit_Expr (Ctx, ChE);
                                          SE : Saved_Expr_Info;
                                       begin
                                          if CE.Kind = EK_Scalar then
                                             Save_Scalar_Slot (Ctx, To_String (CE.Reg), To_String (CE.Pir_Type), CE.Align, SE.Ptr_Reg, SE.Is_Global);
                                             SE.Pir_Type   := CE.Pir_Type;
                                             SE.Ada_Type   := CE.Ada_Type;
                                             SE.Align      := CE.Align;
                                             SE.Owner_Subp := Ctx.Cur_Subp_Key;
                                             Ctx.Saved_Expr_Vals.Include (Tree_Key (ChE), SE);
                                             Exp_Keys.Append (Tree_Key (ChE));
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end loop;
                        end;
                        if Cur_D < ND then
                           Pre_Eval_Subagg_Choices (D (AS_EXP, Item_S), Cur_D + 1);
                        end if;
                     else
                        if Cur_D < ND then
                           Pre_Eval_Subagg_Choices (Item_S, Cur_D + 1);
                        end if;
                     end if;
                  end loop;
               end;
            end Pre_Eval_Subagg_Choices;
         begin
            Pre_Eval_Subagg_Choices (Agg_Node, 1);
         end;
      end if;
   end Emit_Agg_Pass1_Bounds;

   procedure Release_Agg_Pass1_Cache
     (Ctx      : in out Context;
      Rng_Keys : U32_Vecs.Vector;
      Exp_Keys : U32_Vecs.Vector)
   is
   begin
      for K_Tmp of Rng_Keys loop
         Ctx.Saved_Type_Ranges.Exclude (K_Tmp);
      end loop;
      for K_Tmp of Exp_Keys loop
         Ctx.Saved_Expr_Vals.Exclude (K_Tmp);
      end loop;
   end Release_Agg_Pass1_Cache;

   procedure Emit_Array_Byte_Size_I64
     (Ctx           : in out Context;
      Firsts        : Str_Array_4;
      Lasts         : Str_Array_4;
      NDims         : Natural;
      Elem_Sz       : Natural;
      Tot_Elems     : out Unbounded_String;
      Tot_Bytes     : out Unbounded_String;
      Is_Bit_Packed : Boolean := False)
   is
      ND    : constant Natural := Natural'Max (1, Natural'Min (NDims, Max_Array_Dims));
      ESz   : constant Natural := Natural'Max (1, Elem_Sz);
      Any_Z : Unbounded_String;
   begin
      if ND = 1 then
         declare
            Len1 : constant String := Emit_Dim_Len_Checked_I64 (Ctx, To_String (Firsts (1)), To_String (Lasts (1)), Storage_Error_Tag (Ctx));
         begin
            Tot_Elems := To_Unbounded_String (Len1);
            if Is_Bit_Packed then
               Tot_Bytes := To_Unbounded_String (Emit_Packed_Byte_Size (Ctx, Len1));
            else
               declare
                  Byt : constant String := Next_Reg (Ctx.E, "asb");
                  Ovf : constant String := Next_Reg (Ctx.E, "asov");
               begin
                  Emit_Inst (Ctx.E, Byt & ", " & Ovf & " = mul_ovf_s.i64 " & Len1 & ", " & Img (ESz));
                  if Ctx.Enable_Checks then
                     Emit_Check_Fail_If (Ctx, Ovf, Storage_Error_Tag (Ctx));
                  end if;
                  Tot_Bytes := To_Unbounded_String (Byt);
               end;
            end if;
         end;
      else
         -- Super-null safe: check if ANY dimension is null (Last < First) BEFORE checking dim-length overflow!
         for D_I in 1 .. ND loop
            declare
               IsZ : constant String := Next_Reg (Ctx.E, "asz");
            begin
               Emit_Inst (Ctx.E, IsZ & " = cmp_lt_s.i64 " & To_String (Lasts (D_I)) & ", " & To_String (Firsts (D_I)));
               if D_I = 1 then
                  Any_Z := To_Unbounded_String (IsZ);
               else
                  declare
                     OrZ : constant String := Next_Reg (Ctx.E, "aso");
                  begin
                     Emit_Inst (Ctx.E, OrZ & " = or.i8 " & To_String (Any_Z) & ", " & IsZ);
                     Any_Z := To_Unbounded_String (OrZ);
                  end;
               end if;
            end;
         end loop;
         declare
            L_Nz   : constant String := Next_Label (Ctx.E, "asnz");
            L_Done : constant String := Next_Label (Ctx.E, "asdn");
            Cur    : Unbounded_String;
            Byt_R  : Unbounded_String;
            Out_T  : constant String := Next_Reg (Ctx.E, "ast");
            Out_B  : constant String := Next_Reg (Ctx.E, "asbt");
         begin
            Emit_Term (Ctx.E, "br " & To_String (Any_Z) & ", " & L_Done & "(0, 0), " & L_Nz);
            Emit_Label (Ctx.E, L_Nz);
            Cur := To_Unbounded_String (Emit_Dim_Len_Checked_I64 (Ctx, To_String (Firsts (1)), To_String (Lasts (1)), Storage_Error_Tag (Ctx)));
            for D_I in 2 .. ND loop
               declare
                  DL  : constant String := Emit_Dim_Len_Checked_I64 (Ctx, To_String (Firsts (D_I)), To_String (Lasts (D_I)), Storage_Error_Tag (Ctx));
                  M   : constant String := Next_Reg (Ctx.E, "asm");
                  Ovf : constant String := Next_Reg (Ctx.E, "asov");
               begin
                  Emit_Inst (Ctx.E, M & ", " & Ovf & " = mul_ovf_s.i64 " & To_String (Cur) & ", " & DL);
                  if Ctx.Enable_Checks then
                     Emit_Check_Fail_If (Ctx, Ovf, Storage_Error_Tag (Ctx));
                  end if;
                  Cur := To_Unbounded_String (M);
               end;
            end loop;
            if Is_Bit_Packed then
               Byt_R := To_Unbounded_String (Emit_Packed_Byte_Size (Ctx, To_String (Cur)));
            else
               declare
                  Byt  : constant String := Next_Reg (Ctx.E, "asb");
                  OvfB : constant String := Next_Reg (Ctx.E, "asob");
               begin
                  Emit_Inst (Ctx.E, Byt & ", " & OvfB & " = mul_ovf_s.i64 " & To_String (Cur) & ", " & Img (ESz));
                  if Ctx.Enable_Checks then
                     Emit_Check_Fail_If (Ctx, OvfB, Storage_Error_Tag (Ctx));
                  end if;
                  Byt_R := To_Unbounded_String (Byt);
               end;
            end if;
            Emit_Term (Ctx.E, "jmp " & L_Done & "(" & To_String (Cur) & ", " & To_String (Byt_R) & ")");
            Emit_Label (Ctx.E, L_Done, Out_T & ": i64, " & Out_B & ": i64");
            Tot_Elems := To_Unbounded_String (Out_T);
            Tot_Bytes := To_Unbounded_String (Out_B);
         end;
      end if;
   end Emit_Array_Byte_Size_I64;

   function Emit_Bit_Load
     (Ctx         : in out Context;
      Base_Ptr    : String;
      Bit_Idx_I64 : String) return String
   is
      Byte_Off : constant String := Next_Reg (Ctx.E, "bbo");
      Bit_Off  : constant String := Next_Reg (Ctx.E, "bto");
      Bit_S8   : constant String := Next_Reg (Ctx.E, "bts");
      BP       : constant String := Next_Reg (Ctx.E, "bbp");
      BV       : constant String := Next_Reg (Ctx.E, "bbv");
      Sh       : constant String := Next_Reg (Ctx.E, "bsh");
      Res      : constant String := Next_Reg (Ctx.E, "bit");
   begin
      Emit_Inst (Ctx.E, Byte_Off & " = shr.i64 " & Bit_Idx_I64 & ", 3");
      Emit_Inst (Ctx.E, Bit_Off  & " = and.i64 " & Bit_Idx_I64 & ", 7");
      Emit_Inst (Ctx.E, Bit_S8   & " = trunc.i8 " & Bit_Off);
      Emit_Inst (Ctx.E, BP       & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_Off);
      Emit_Inst (Ctx.E, BV       & " = load.i8 " & BP & ", align 1");
      Emit_Inst (Ctx.E, Sh       & " = shr.i8 " & BV & ", " & Bit_S8);
      Emit_Inst (Ctx.E, Res      & " = and.i8 " & Sh & ", 1");
      return Res;
   end Emit_Bit_Load;

   procedure Emit_Bit_Store
     (Ctx         : in out Context;
      Base_Ptr    : String;
      Bit_Idx_I64 : String;
      Val_I8      : String)
   is
      Byte_Off : constant String := Next_Reg (Ctx.E, "sbo");
      Bit_Off  : constant String := Next_Reg (Ctx.E, "sto");
      Bit_S8   : constant String := Next_Reg (Ctx.E, "sts");
      BP       : constant String := Next_Reg (Ctx.E, "sbp");
      Old_V    : constant String := Next_Reg (Ctx.E, "sov");
      Mask     : constant String := Next_Reg (Ctx.E, "smk");
      NMask    : constant String := Next_Reg (Ctx.E, "snm");
      Clrd     : constant String := Next_Reg (Ctx.E, "scl");
      B1       : constant String := Next_Reg (Ctx.E, "sb1");
      Set_B    : constant String := Next_Reg (Ctx.E, "ssb");
      New_V    : constant String := Next_Reg (Ctx.E, "snv");
   begin
      Emit_Inst (Ctx.E, Byte_Off & " = shr.i64 " & Bit_Idx_I64 & ", 3");
      Emit_Inst (Ctx.E, Bit_Off  & " = and.i64 " & Bit_Idx_I64 & ", 7");
      Emit_Inst (Ctx.E, Bit_S8   & " = trunc.i8 " & Bit_Off);
      Emit_Inst (Ctx.E, BP       & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_Off);
      Emit_Inst (Ctx.E, Old_V    & " = load.i8 " & BP & ", align 1");
      Emit_Inst (Ctx.E, Mask     & " = shl.i8 1, " & Bit_S8);
      Emit_Inst (Ctx.E, NMask    & " = xor.i8 " & Mask & ", -1");
      Emit_Inst (Ctx.E, Clrd     & " = and.i8 " & Old_V & ", " & NMask);
      Emit_Inst (Ctx.E, B1       & " = and.i8 " & Val_I8 & ", 1");
      Emit_Inst (Ctx.E, Set_B    & " = shl.i8 " & B1 & ", " & Bit_S8);
      Emit_Inst (Ctx.E, New_V    & " = or.i8 " & Clrd & ", " & Set_B);
      Emit_Inst (Ctx.E, "store.i8 " & New_V & ", " & BP & ", align 1");
   end Emit_Bit_Store;

   function Emit_Packed_Byte_Size
     (Ctx            : in out Context;
      Total_Bits_I64 : String) return String
   is
      Pos : constant String := Next_Reg (Ctx.E, "pbp");
      P7  : constant String := Next_Reg (Ctx.E, "pb7");
      Sh  : constant String := Next_Reg (Ctx.E, "pbs");
      Res : constant String := Next_Reg (Ctx.E, "pbr");
   begin
      -- Branchless (Total_Bits > 0 ? (Total_Bits + 7) >> 3 : 0), safe even if Total_Bits = 0
      Emit_Inst (Ctx.E, Pos & " = cmp_gt_s.i64 " & Total_Bits_I64 & ", 0");
      Emit_Inst (Ctx.E, P7  & " = add.i64 " & Total_Bits_I64 & ", 7 [wrap]");
      Emit_Inst (Ctx.E, Sh  & " = shr.i64 " & P7 & ", 3");
      Emit_Inst (Ctx.E, Res & " = select.i64 " & Pos & ", " & Sh & ", 0");
      return Res;
   end Emit_Packed_Byte_Size;

   procedure Emit_Packed_Tail_Mask
     (Ctx            : in out Context;
      Base_Ptr       : String;
      Total_Bits_I64 : String)
   is
      Rem_B : constant String := Next_Reg (Ctx.E, "ptrm");
      Has_R : constant String := Next_Reg (Ctx.E, "pth");
      L_Do  : constant String := Next_Label (Ctx.E, "ptdo");
      L_End : constant String := Next_Label (Ctx.E, "ptdn");
   begin
      Emit_Inst (Ctx.E, Rem_B & " = and.i64 " & Total_Bits_I64 & ", 7");
      Emit_Inst (Ctx.E, Has_R & " = cmp_ne.i64 " & Rem_B & ", 0");
      Emit_Term (Ctx.E, "br " & Has_R & ", " & L_Do & ", " & L_End);
      Emit_Label (Ctx.E, L_Do);
      declare
         Last_Idx : constant String := Next_Reg (Ctx.E, "ptli");
         LP       : constant String := Next_Reg (Ctx.E, "ptlp");
         Old_B    : constant String := Next_Reg (Ctx.E, "ptob");
         R8       : constant String := Next_Reg (Ctx.E, "ptr8");
         Sh1      : constant String := Next_Reg (Ctx.E, "pts1");
         Msk      : constant String := Next_Reg (Ctx.E, "ptmk");
         Cln      : constant String := Next_Reg (Ctx.E, "ptcl");
      begin
         Emit_Inst (Ctx.E, Last_Idx & " = shr.i64 " & Total_Bits_I64 & ", 3");
         Emit_Inst (Ctx.E, LP       & " = ptr_add.i64 " & Base_Ptr & ", " & Last_Idx);
         Emit_Inst (Ctx.E, Old_B    & " = load.i8 " & LP & ", align 1");
         Emit_Inst (Ctx.E, R8       & " = trunc.i8 " & Rem_B);
         Emit_Inst (Ctx.E, Sh1      & " = shl.i8 1, " & R8);
         Emit_Inst (Ctx.E, Msk      & " = sub.i8 " & Sh1 & ", 1 [wrap]");
         Emit_Inst (Ctx.E, Cln      & " = and.i8 " & Old_B & ", " & Msk);
         Emit_Inst (Ctx.E, "store.i8 " & Cln & ", " & LP & ", align 1");
         Emit_Term (Ctx.E, "jmp " & L_End);
      end;
      Emit_Label (Ctx.E, L_End);
   end Emit_Packed_Tail_Mask;

   procedure Emit_Packed_Bit_Copy
     (Ctx         : in out Context;
      Dst_Ptr     : String;
      Dst_Bit_Off : String;
      Src_Ptr     : String;
      Src_Bit_Off : String;
      Count_I64   : String;
      May_Alias   : Boolean := True)
   is
      Use_Dst_Off : constant String := (if Dst_Bit_Off'Length > 0 then Dst_Bit_Off else "0");
      Use_Src_Off : constant String := (if Src_Bit_Off'Length > 0 then Src_Bit_Off else "0");
   begin
      if Use_Dst_Off = "0" and then Use_Src_Off = "0" then
         declare
            Byt : constant String := Emit_Packed_Byte_Size (Ctx, Count_I64);
         begin
            Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_Ptr & ", " & Byt & ", align 1");
            Emit_Packed_Tail_Mask (Ctx, Dst_Ptr, Count_I64);
            return;
         end;
      end if;
      -- General bit-offset copy: if source and dest may alias (e.g. overlapping slice assignment),
      -- stage source bits into a fresh secondary-stack buffer first so overlap is always exact.
      declare
         Read_Ptr : Unbounded_String := To_Unbounded_String (Src_Ptr);
         Read_Off : Unbounded_String := To_Unbounded_String (Use_Src_Off);
      begin
         if May_Alias then
            declare
               Byt   : constant String := Emit_Packed_Byte_Size (Ctx, Count_I64);
               AlB   : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, Byt, 1, "pbc");
               Tmp_U : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", 1", "ptr", Tmp_U);
               Emit_Inst (Ctx.E, "memset " & To_String (Tmp_U) & ", 0, " & AlB & ", align 1");
               Emit_Packed_Bit_Copy (Ctx, To_String (Tmp_U), "0", Src_Ptr, Use_Src_Off, Count_I64, May_Alias => False);
               Read_Ptr := Tmp_U;
               Read_Off := To_Unbounded_String ("0");
            end;
         end if;
         declare
            L_H : constant String := Next_Label (Ctx.E, "pbc_h");
            L_B : constant String := Next_Label (Ctx.E, "pbc_b");
            L_E : constant String := Next_Label (Ctx.E, "pbc_e");
            IR  : constant String := Next_Reg (Ctx.E, "pbci");
            Cnd : constant String := Next_Reg (Ctx.E, "pbcc");
            SI  : Unbounded_String;
            DI  : Unbounded_String;
            BV  : Unbounded_String;
            Nx  : constant String := Next_Reg (Ctx.E, "pbcn");
         begin
            Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
            Emit_Label (Ctx.E, L_H, IR & ": i64");
            Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & Count_I64);
            Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
            Emit_Label (Ctx.E, L_B);
            if To_String (Read_Off) = "0" then
               SI := To_Unbounded_String (IR);
            else
               declare
                  R_S : constant String := Next_Reg (Ctx.E, "pbcs");
               begin
                  Emit_Inst (Ctx.E, R_S & " = add.i64 " & To_String (Read_Off) & ", " & IR);
                  SI := To_Unbounded_String (R_S);
               end;
            end if;
            if Use_Dst_Off = "0" then
               DI := To_Unbounded_String (IR);
            else
               declare
                  R_D : constant String := Next_Reg (Ctx.E, "pbcd");
               begin
                  Emit_Inst (Ctx.E, R_D & " = add.i64 " & Use_Dst_Off & ", " & IR);
                  DI := To_Unbounded_String (R_D);
               end;
            end if;
            BV := To_Unbounded_String (Emit_Bit_Load (Ctx, To_String (Read_Ptr), To_String (SI)));
            Emit_Bit_Store (Ctx, Dst_Ptr, To_String (DI), To_String (BV));
            Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
            Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
            Emit_Label (Ctx.E, L_E);
         end;
      end;
   end Emit_Packed_Bit_Copy;

   function Emit_Materialize_Bit_Slice
     (Ctx : in out Context;
      Src : Expr_Val) return Expr_Val
   is
      Res : Expr_Val := Src;
   begin
      if not Src.Is_Bit_Packed or else Length (Src.Bit_Idx_Reg) = 0 then
         return Src;
      end if;
      declare
         ND    : constant Natural := Natural'Max (1, Natural'Min ((if Src.NDims > 0 then Src.NDims else 1), Max_Array_Dims));
         Fs, Ls : Str_Array_4;
         Tot64 : Unbounded_String;
         Byt64 : Unbounded_String;
         AlB   : Unbounded_String;
         Buf_U : Unbounded_String;
      begin
         for D_I in 1 .. ND loop
            Get_Array_Dim_Bounds (Ctx, Src, D_I, Fs (D_I), Ls (D_I));
         end loop;
         Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND, 1, Tot64, Byt64, Is_Bit_Packed => True);
         AlB := To_Unbounded_String (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt64), 1, "pbsl"));
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (AlB) & ", 1", "ptr", Buf_U);
         Emit_Inst (Ctx.E, "memset " & To_String (Buf_U) & ", 0, " & To_String (AlB) & ", align 1");
         Emit_Packed_Bit_Copy (Ctx, To_String (Buf_U), "0", To_String (Src.Reg), To_String (Src.Bit_Idx_Reg), To_String (Tot64), May_Alias => False);
         Res.Reg         := Buf_U;
         Res.Bit_Idx_Reg := Null_Unbounded_String;
         Res.Align       := 1;
         return Res;
      end;
   end Emit_Materialize_Bit_Slice;

   procedure Emit_Array_Length_Check
     (Ctx   : in out Context;
      LHS   : Expr_Val;
      RHS   : Expr_Val;
      NDims : Natural)
   is
      ND : constant Natural := Natural'Max (1, Natural'Min (NDims, Max_Array_Dims));
      Any_Mis : Unbounded_String;
      L_Null  : Unbounded_String;
      R_Null  : Unbounded_String;
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      for D_I in 1 .. ND loop
         declare
            LF, LL, RF, RL : Unbounded_String;
            LZ  : constant String := Next_Reg (Ctx.E, "allz");
            RZ  : constant String := Next_Reg (Ctx.E, "alrz");
            DL  : constant String := Next_Reg (Ctx.E, "aldl");
            DR  : constant String := Next_Reg (Ctx.E, "aldr");
            DN  : constant String := Next_Reg (Ctx.E, "aldn");
            DS  : constant String := Next_Reg (Ctx.E, "alds");
            LNN : constant String := Next_Reg (Ctx.E, "alln");
            SM  : constant String := Next_Reg (Ctx.E, "alsm");
            Mis : constant String := Next_Reg (Ctx.E, "almis");
         begin
            -- Exact full-64-bit length comparison without saturation:
            -- dims match iff (LZ = RZ) and (not LZ => (LL - LF) = (RL - RF)) using wrapping i64 sub
            Get_Array_Dim_Bounds (Ctx, LHS, D_I, LF, LL);
            Get_Array_Dim_Bounds (Ctx, RHS, D_I, RF, RL);
            Emit_Inst (Ctx.E, LZ  & " = cmp_lt_s.i64 " & To_String (LL) & ", " & To_String (LF));
            Emit_Inst (Ctx.E, RZ  & " = cmp_lt_s.i64 " & To_String (RL) & ", " & To_String (RF));
            Emit_Inst (Ctx.E, DL  & " = sub.i64 " & To_String (LL) & ", " & To_String (LF));
            Emit_Inst (Ctx.E, DR  & " = sub.i64 " & To_String (RL) & ", " & To_String (RF));
            Emit_Inst (Ctx.E, DN  & " = xor.i8 " & LZ & ", " & RZ);
            Emit_Inst (Ctx.E, DS  & " = cmp_ne.i64 " & DL & ", " & DR);
            Emit_Inst (Ctx.E, LNN & " = xor.i8 " & LZ & ", 1");
            Emit_Inst (Ctx.E, SM  & " = and.i8 " & LNN & ", " & DS);
            Emit_Inst (Ctx.E, Mis & " = or.i8 " & DN & ", " & SM);
            if D_I = 1 then
               Any_Mis := To_Unbounded_String (Mis);
               L_Null  := To_Unbounded_String (LZ);
               R_Null  := To_Unbounded_String (RZ);
            else
               declare
                  M2 : constant String := Next_Reg (Ctx.E, "alm2");
                  L2 : constant String := Next_Reg (Ctx.E, "all2");
                  R2 : constant String := Next_Reg (Ctx.E, "alr2");
               begin
                  Emit_Inst (Ctx.E, M2 & " = or.i8 " & To_String (Any_Mis) & ", " & Mis);
                  Emit_Inst (Ctx.E, L2 & " = or.i8 " & To_String (L_Null) & ", " & LZ);
                  Emit_Inst (Ctx.E, R2 & " = or.i8 " & To_String (R_Null) & ", " & RZ);
                  Any_Mis := To_Unbounded_String (M2);
                  L_Null  := To_Unbounded_String (L2);
                  R_Null  := To_Unbounded_String (R2);
               end;
            end if;
         end;
      end loop;
      -- Ada 83 LRM 5.2.1(2): two null arrays of the same type always match lengths!
      declare
         Both_Null : constant String := Next_Reg (Ctx.E, "albn");
         Not_Both  : constant String := Next_Reg (Ctx.E, "alnb");
         Bad       : constant String := Next_Reg (Ctx.E, "albad");
      begin
         Emit_Inst (Ctx.E, Both_Null & " = and.i8 " & To_String (L_Null) & ", " & To_String (R_Null));
         Emit_Inst (Ctx.E, Not_Both  & " = xor.i8 " & Both_Null & ", 1");
         Emit_Inst (Ctx.E, Bad       & " = and.i8 " & To_String (Any_Mis) & ", " & Not_Both);
         Emit_Check_Fail_If (Ctx, Bad);
      end;
   end Emit_Array_Length_Check;

   -- Helper: true if T is an access type whose base designated type is an unconstrained array
   function Is_Access_To_Uncon_Array (Ctx : Context; T : TREE) return Boolean is
      R : constant TREE := Subst_Resolve_Type (Ctx, T);
      B : constant TREE := Subst_Base_Type (Ctx, T);
   begin
      if not Is_Void_Tree (B) and then (KIND (B) = DN_ACCESS or else KIND (B) = DN_CONSTRAINED_ACCESS) then
         declare
            DT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, B));
         begin
            if not Is_Void_Tree (DT) and then KIND (DT) = DN_ARRAY then
               return True;
            end if;
         end;
      end if;
      if not Is_Void_Tree (R) and then (KIND (R) = DN_ACCESS or else KIND (R) = DN_CONSTRAINED_ACCESS) then
         declare
            DT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, R));
         begin
            if not Is_Void_Tree (DT) and then KIND (DT) = DN_ARRAY then
               return True;
            end if;
         end;
      end if;
      return False;
   end Is_Access_To_Uncon_Array;

   procedure Emit_Store_Arr_Desc
     (Ctx      : in out Context;
      Desc_Ptr : String;
      Data_Ptr : String;
      Firsts   : Str_Array_4;
      Lasts    : Str_Array_4;
      ND       : Natural;
      Desc_Ty  : String := "@__ada_arr_desc";
      Align    : Natural := 8)
   is
      P0 : constant String := Next_Reg (Ctx.E, "adp0");
      Al : constant String := Img (Natural'Max (1, Natural'Min (8, Align)));
   begin
      Emit_Inst (Ctx.E, P0 & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", 0");
      Emit_Inst (Ctx.E, "store.ptr " & Data_Ptr & ", " & P0 & ", align " & Al);
      for D_Idx in 1 .. Natural'Min (ND, Max_Array_Dims) loop
         declare
            FP : constant String := Next_Reg (Ctx.E, "adfp");
            LP : constant String := Next_Reg (Ctx.E, "adlp");
         begin
            Emit_Inst (Ctx.E, FP & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", " & Img (2 * D_Idx - 1));
            Emit_Inst (Ctx.E, "store.i64 " & To_String (Firsts (D_Idx)) & ", " & FP & ", align " & Al);
            Emit_Inst (Ctx.E, LP & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", " & Img (2 * D_Idx));
            Emit_Inst (Ctx.E, "store.i64 " & To_String (Lasts (D_Idx)) & ", " & LP & ", align " & Al);
         end;
      end loop;
   end Emit_Store_Arr_Desc;

   procedure Emit_Unpack_Arr_Desc
     (Ctx      : in out Context;
      Desc_Ptr : String;
      Des_T    : TREE;
      Out_Val  : out Expr_Val;
      Desc_Ty  : String := "@__ada_arr_desc";
      Align    : Natural := 8)
   is
      DTI : constant Type_Info := Get_Type_Info (Ctx, Des_T);
      ETI : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
      ND  : constant Natural := Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims));
      P0  : constant String := Next_Reg (Ctx.E, "adp");
      D0  : constant String := Next_Reg (Ctx.E, "add");
      Al  : constant String := Img (Natural'Max (1, Natural'Min (8, Align)));
   begin
      Emit_Inst (Ctx.E, P0 & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", 0");
      Emit_Inst (Ctx.E, D0 & " = load.ptr " & P0 & ", align " & Al);
      Out_Val.Kind          := EK_Slice;
      Out_Val.Reg           := To_Unbounded_String (D0);
      Out_Val.Pir_Type      := To_Unbounded_String ("ptr");
      Out_Val.Ada_Type      := Des_T;
      Out_Val.Align         := (if DTI.Is_Bit_Packed then 1 else ETI.Align);
      Out_Val.NDims         := ND;
      Out_Val.Is_Bit_Packed := DTI.Is_Bit_Packed;
      Out_Val.Bit_Idx_Reg   := Null_Unbounded_String;
      for D_Idx in 1 .. ND loop
         declare
            FP : constant String := Next_Reg (Ctx.E, "adfp");
            FV : constant String := Next_Reg (Ctx.E, "adfv");
            LP : constant String := Next_Reg (Ctx.E, "adlp");
            LV : constant String := Next_Reg (Ctx.E, "adlv");
         begin
            Emit_Inst (Ctx.E, FP & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", " & Img (2 * D_Idx - 1));
            Emit_Inst (Ctx.E, FV & " = load.i64 " & FP & ", align " & Al);
            Emit_Inst (Ctx.E, LP & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", " & Img (2 * D_Idx));
            Emit_Inst (Ctx.E, LV & " = load.i64 " & LP & ", align " & Al);
            Out_Val.First_Regs (D_Idx) := To_Unbounded_String (FV);
            Out_Val.Last_Regs (D_Idx)  := To_Unbounded_String (LV);
         end;
      end loop;
   end Emit_Unpack_Arr_Desc;

   procedure Emit_Exact_Bounds_Check
     (Ctx    : in out Context;
      F1, L1 : Str_Array_4;
      F2, L2 : Str_Array_4;
      NDims  : Natural)
   is
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      for D_I in 1 .. Natural'Min (NDims, Max_Array_Dims) loop
         declare
            C1  : constant String := Next_Reg (Ctx.E, "eb1");
            C2  : constant String := Next_Reg (Ctx.E, "eb2");
            Bad : constant String := Next_Reg (Ctx.E, "ebb");
         begin
            Emit_Inst (Ctx.E, C1 & " = cmp_ne.i64 " & To_String (F1 (D_I)) & ", " & To_String (F2 (D_I)));
            Emit_Inst (Ctx.E, C2 & " = cmp_ne.i64 " & To_String (L1 (D_I)) & ", " & To_String (L2 (D_I)));
            Emit_Inst (Ctx.E, Bad & " = or.i8 " & C1 & ", " & C2);
            Emit_Check_Fail_If (Ctx, Bad);
         end;
      end loop;
   end Emit_Exact_Bounds_Check;

   procedure Emit_Non_Null_Index_Check
     (Ctx      : in out Context;
      First_64 : String;
      Last_64  : String;
      Idx_Type : TREE)
   is
   begin
      if not Ctx.Enable_Checks or else Is_Void_Tree (Idx_Type) then
         return;
      end if;
      declare
         NE  : constant String := Next_Reg (Ctx.E, "nnne");
         L_C : constant String := Next_Label (Ctx.E, "nnc");
         L_O : constant String := Next_Label (Ctx.E, "nno");
      begin
         Emit_Inst (Ctx.E, NE & " = cmp_le_s.i64 " & First_64 & ", " & Last_64);
         Emit_Term (Ctx.E, "br " & NE & ", " & L_C & ", " & L_O);
         Emit_Label (Ctx.E, L_C);
         Emit_Range_Check (Ctx, First_64, "i64", Idx_Type);
         Emit_Range_Check (Ctx, Last_64, "i64", Idx_Type);
         Emit_Term (Ctx.E, "jmp " & L_O);
         Emit_Label (Ctx.E, L_O);
      end;
   end Emit_Non_Null_Index_Check;

   -- Emit a null pointer check on an access value
   procedure Emit_Null_Check (Ctx : in out Context; Ptr_Reg : String) is
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      declare
         Is_Null : constant String := Next_Reg (Ctx.E, "nchk");
      begin
         Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & Ptr_Reg & ", 0");
         Emit_Check_Fail_If (Ctx, Is_Null);
      end;
   end Emit_Null_Check;

   function Expr_Has_Unbound_Discr (Ctx : Context; Node : TREE; Depth : Natural := 0) return Boolean is
      K : NODE_NAME;
   begin
      if Is_Void_Tree (Node) or else Depth > 16 then
         return False;
      end if;
      K := KIND (Node);
      case K is
         when DN_USED_OBJECT_ID =>
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Node)));
            begin
               return not Is_Void_Tree (Def)
                 and then KIND (Def) = DN_DISCRIMINANT_ID
                 and then not Ctx.Vars.Contains (Tree_Key (Def));
            end;
         when DN_RANGE =>
            return Expr_Has_Unbound_Discr (Ctx, D (AS_EXP1, Node), Depth + 1)
              or else Expr_Has_Unbound_Discr (Ctx, D (AS_EXP2, Node), Depth + 1);
         when DN_INTEGER | DN_ENUMERATION =>
            return Expr_Has_Unbound_Discr (Ctx, D (SM_RANGE, Node), Depth + 1);
         when DN_CONSTRAINED_ARRAY =>
            return Expr_Has_Unbound_Discr (Ctx, D (SM_INDEX_SUBTYPE_S, Node), Depth + 1);
         when DN_CONSTRAINED_RECORD =>
            return Expr_Has_Unbound_Discr (Ctx, D (SM_NORMALIZED_DSCRMT_S, Node), Depth + 1);
         when DN_CONSTRAINED_ACCESS =>
            return Expr_Has_Unbound_Discr (Ctx, D (SM_DESIG_TYPE, Node), Depth + 1);
         when DN_SCALAR_S | DN_EXP_S =>
            declare
               L : SEQ_TYPE := LIST (Node);
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  if Expr_Has_Unbound_Discr (Ctx, It, Depth + 1) then
                     return True;
                  end if;
               end loop;
               return False;
            end;
         when DN_PARENTHESIZED | DN_CONVERSION | DN_QUALIFIED =>
            return Expr_Has_Unbound_Discr (Ctx, D (AS_EXP, Node), Depth + 1);
         when DN_FUNCTION_CALL =>
            return Expr_Has_Unbound_Discr (Ctx, D (SM_NORMALIZED_PARAM_S, Node), Depth + 1);
         when others =>
            return False;
      end case;
   end Expr_Has_Unbound_Discr;

   procedure Emit_Discriminant_Check
     (Ctx        : in out Context;
      Rec_Ptr    : String;
      Target_Rec : TREE;
      Is_Access  : Boolean := False;
      Tag        : String := "")
   is
      RT : TREE := Subst_Resolve_Type (Ctx, Target_Rec);
      RT_Orig : constant TREE := RT;
   begin
      if not Ctx.Enable_Checks or else Is_Void_Tree (RT) then
         return;
      end if;
      if Is_Access then
         if KIND (RT) /= DN_ACCESS and then KIND (RT) /= DN_CONSTRAINED_ACCESS then
            return;
         end if;
         RT := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT));
      end if;
      if Is_Void_Tree (RT) then
         return;
      end if;
      if Is_Access and then KIND (RT) = DN_CONSTRAINED_ARRAY
        and then Is_Access_To_Uncon_Array (Ctx, RT_Orig)
      then
         -- LRM 3.8(4) / 4.6(11): constrained access-to-array exact bound check (skip if null)
         declare
            Sub_S  : constant TREE := D (SM_INDEX_SUBTYPE_S, RT);
            Is_N   : constant String := Next_Reg (Ctx.E, "acn");
            L_Do   : constant String := Next_Label (Ctx.E, "acd");
            L_Skip : constant String := Next_Label (Ctx.E, "acs");
            IL     : SEQ_TYPE := (if not Is_Void_Tree (Sub_S) then LIST (Sub_S) else MAKE);
            Idx_T  : TREE;
            Dim    : Natural := 0;
         begin
            if Is_Void_Tree (Sub_S) then
               return;
            end if;
            declare
               CL    : SEQ_TYPE := LIST (Sub_S);
               CI    : TREE;
               Tag_S : constant String := To_String (Ctx.Gen_Inst_Tag);
            begin
               while not IS_EMPTY (CL) loop
                  POP (CL, CI);
                  declare
                     CI_R : constant TREE := Subst_Resolve_Type (Ctx, CI);
                  begin
                     if not Is_Void_Tree (CI_R)
                       and then not Ctx.Saved_Type_Ranges.Contains (Inst_Tagged_Key (Tree_Key (CI_R), Tag_S))
                       and then not Ctx.Saved_Type_Ranges.Contains (Tree_Key (CI_R))
                       and then Expr_Has_Unbound_Discr (Ctx, CI_R)
                     then
                        return;
                     end if;
                  end;
               end loop;
            end;
            Emit_Inst (Ctx.E, Is_N & " = cmp_eq.ptr " & Rec_Ptr & ", 0");
            Emit_Term (Ctx.E, "br " & Is_N & ", " & L_Skip & ", " & L_Do);
            Emit_Label (Ctx.E, L_Do);
            while not IS_EMPTY (IL) and then Dim < Max_Array_Dims loop
               POP (IL, Idx_T);
               Dim := Dim + 1;
               declare
                  FP  : constant String := Next_Reg (Ctx.E, "acfp");
                  FV  : constant String := Next_Reg (Ctx.E, "acfv");
                  LP  : constant String := Next_Reg (Ctx.E, "aclp");
                  LV  : constant String := Next_Reg (Ctx.E, "aclv");
                  TF, TL : Unbounded_String;
                  CF  : constant String := Next_Reg (Ctx.E, "accf");
                  CL  : constant String := Next_Reg (Ctx.E, "accl");
                  Bad : constant String := Next_Reg (Ctx.E, "acbd");
               begin
                  Emit_Inst (Ctx.E, FP & " = field_ptr @__ada_arr_desc, " & Rec_Ptr & ", " & Img (2 * Dim - 1));
                  Emit_Inst (Ctx.E, FV & " = load.i64 " & FP & ", align 8");
                  Emit_Inst (Ctx.E, LP & " = field_ptr @__ada_arr_desc, " & Rec_Ptr & ", " & Img (2 * Dim));
                  Emit_Inst (Ctx.E, LV & " = load.i64 " & LP & ", align 8");
                  Emit_Index_Bounds (Ctx, Idx_T, TF, TL);
                  Emit_Inst (Ctx.E, CF & " = cmp_ne.i64 " & FV & ", " & To_String (TF));
                  Emit_Inst (Ctx.E, CL & " = cmp_ne.i64 " & LV & ", " & To_String (TL));
                  Emit_Inst (Ctx.E, Bad & " = or.i8 " & CF & ", " & CL);
                  Emit_Check_Fail_If (Ctx, Bad, Tag);
               end;
            end loop;
            Emit_Term (Ctx.E, "jmp " & L_Skip);
            Emit_Label (Ctx.E, L_Skip);
         end;
         return;
      end if;
      if KIND (RT) /= DN_CONSTRAINED_RECORD then
         return;
      end if;
      declare
         BT  : constant TREE := Subst_Base_Type (Ctx, RT);
         DS  : constant TREE := (if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then D (SM_DISCRIMINANT_S, BT) else CONST_VOID);
         ND  : constant TREE := D (SM_NORMALIZED_DSCRMT_S, RT);
         RTI : constant Type_Info := Get_Type_Info (Ctx, BT);
         L_Skip : Unbounded_String;
      begin
         if Is_Void_Tree (DS) or else Is_Void_Tree (ND)
           or else (not Ctx.Saved_Type_Discs.Contains (Inst_Tagged_Key (Tree_Key (RT), To_String (Ctx.Gen_Inst_Tag)))
                    and then not Ctx.Saved_Type_Discs.Contains (Tree_Key (RT))
                    and then Expr_Has_Unbound_Discr (Ctx, ND))
         then
            return;
         end if;
         if Is_Access then
            -- Null access value satisfies any discriminant constraint (LRM 4.6/3.8)
            declare
               Is_N : constant String := Next_Reg (Ctx.E, "dcn");
               L_Do : constant String := Next_Label (Ctx.E, "dcd");
            begin
               L_Skip := To_Unbounded_String (Next_Label (Ctx.E, "dcs"));
               Emit_Inst (Ctx.E, Is_N & " = cmp_eq.ptr " & Rec_Ptr & ", 0");
               Emit_Term (Ctx.E, "br " & Is_N & ", " & To_String (L_Skip) & ", " & L_Do);
               Emit_Label (Ctx.E, L_Do);
            end;
         end if;
         declare
            DL   : SEQ_TYPE := LIST (DS);
            NDL  : SEQ_TYPE := LIST (ND);
            DD   : TREE;
            FIdx : Natural := 0;
         begin
            while not IS_EMPTY (DL) and then not IS_EMPTY (NDL) loop
               POP (DL, DD);
               if KIND (DD) = DN_DSCRMT_DECL then
                  declare
                     NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                     DID : TREE;
                     Exp : TREE;
                  begin
                     while not IS_EMPTY (NS) and then not IS_EMPTY (NDL) loop
                        POP (NS, DID);
                        POP (NDL, Exp);
                        declare
                           CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DID));
                           CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                           FP  : constant String := Next_Reg (Ctx.E, "dcfp");
                           Act : constant String := Next_Reg (Ctx.E, "dcav");
                           ER  : Unbounded_String;
                           Neq : constant String := Next_Reg (Ctx.E, "dcne");
                        begin
                           if not Try_Load_Saved_Disc_I64 (Ctx, RT, FIdx + 1, CT, ER) then
                              declare
                                 EV : constant Expr_Val := Emit_Expr (Ctx, Exp, CT);
                              begin
                                 ER := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Ada_Type));
                              end;
                           end if;
                           declare
                              DK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, RT, DID);
                           begin
                              if Ctx.Fields.Contains (DK) then
                                 declare
                                    FE  : constant Field_Entry := Ctx.Fields.Element (DK);
                                    FV6 : constant String := Emit_Load_Field_I64 (Ctx, Rec_Ptr, To_String (RTI.Pir_Type), FE, CT, CTI);
                                 begin
                                    Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & FV6 & ", " & To_String (ER));
                                 end;
                              else
                                 Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (RTI.Pir_Type) & ", " & Rec_Ptr & ", " & Img (FIdx));
                                 Emit_Inst (Ctx.E, Act & " = load." & To_String (CTI.Pir_Type) & " " & FP & ", align " & Img (CTI.Align));
                                 Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & Emit_Widen_To_I64 (Ctx, Act, To_String (CTI.Pir_Type), CT) & ", " & To_String (ER));
                              end if;
                           end;
                           Emit_Check_Fail_If (Ctx, Neq, Tag);
                        end;
                        FIdx := FIdx + 1;
                     end loop;
                  end;
               end if;
            end loop;
         end;
         if Is_Access then
            Emit_Term (Ctx.E, "jmp " & To_String (L_Skip));
            Emit_Label (Ctx.E, To_String (L_Skip));
         end if;
      end;
   end Emit_Discriminant_Check;

   -- LRM 4.6(9) (c46043a, c46044a, c64103c/d): check that array component subtypes have matching constraints!
   procedure Emit_Subtypes_Match_Check
     (Ctx         : in out Context;
      Src_T       : TREE;
      Dst_T       : TREE;
      Depth       : Natural := 0;
      For_Generic : Boolean := False)
   is
      ST : constant TREE := Subst_Resolve_Type (Ctx, Src_T);
      DT : constant TREE := Subst_Resolve_Type (Ctx, Dst_T);

      procedure Emit_Check_Range_Equiv
        (A1, B1, A2, B2   : String;
         Is_Float         : Boolean := False;
         Allow_Null_Equiv : Boolean := True)
      is
         Gt_Op : constant String := (if Is_Float then "fcmp_ogt.f64 " else "cmp_gt_s.i64 ");
         Eq_Op : constant String := (if Is_Float then "fcmp_oeq.f64 " else "cmp_eq.i64 ");
         E1 : constant String := Next_Reg (Ctx.E, "sme1");
         E2 : constant String := Next_Reg (Ctx.E, "sme2");
         BE : constant String := Next_Reg (Ctx.E, "smbe");
         Bd : constant String := Next_Reg (Ctx.E, "smbd");
      begin
         Emit_Inst (Ctx.E, E1 & " = " & Eq_Op & A1 & ", " & A2);
         Emit_Inst (Ctx.E, E2 & " = " & Eq_Op & B1 & ", " & B2);
         Emit_Inst (Ctx.E, BE & " = and.i8 " & E1 & ", " & E2);
         if Allow_Null_Equiv then
            declare
               N1 : constant String := Next_Reg (Ctx.E, "smn1");
               N2 : constant String := Next_Reg (Ctx.E, "smn2");
               BN : constant String := Next_Reg (Ctx.E, "smbn");
               Ok : constant String := Next_Reg (Ctx.E, "smok");
            begin
               Emit_Inst (Ctx.E, N1 & " = " & Gt_Op & A1 & ", " & B1);
               Emit_Inst (Ctx.E, N2 & " = " & Gt_Op & A2 & ", " & B2);
               Emit_Inst (Ctx.E, BN & " = and.i8 " & N1 & ", " & N2);
               Emit_Inst (Ctx.E, Ok & " = or.i8 " & BN & ", " & BE);
               Emit_Inst (Ctx.E, Bd & " = xor.i8 " & Ok & ", 1");
            end;
         else
            Emit_Inst (Ctx.E, Bd & " = xor.i8 " & BE & ", 1");
         end if;
         Emit_Check_Fail_If (Ctx, Bd);
      end Emit_Check_Range_Equiv;
   begin
      if not Ctx.Enable_Checks or else Depth > 6
        or else Is_Void_Tree (ST) or else Is_Void_Tree (DT) or else ST = DT
      then
         return;
      end if;

      if KIND (ST) in DN_INTEGER | DN_ENUMERATION and then KIND (DT) in DN_INTEGER | DN_ENUMERATION then
         declare
            L1, H1, L2, H2 : Unbounded_String;
            T1, T2         : Unbounded_String;
            procedure Get_Sc_Bounds (T : TREE; PT, Lo, Hi : out Unbounded_String) is
               St : Boolean;
               LoI, HiI : Integer_64;
               TI : constant Type_Info := Get_Type_Info (Ctx, T);
            begin
               PT := TI.Pir_Type;
               Get_Discrete_Bounds (T, St, LoI, HiI);
               if St then
                  declare
                     Is_U : constant Boolean := Is_Unsigned_Scalar (T, To_String (PT));
                  begin
                     if not Fits_In_Pir_Ty (LoI, To_String (PT), Is_U)
                       or else not Fits_In_Pir_Ty (HiI, To_String (PT), Is_U)
                     then
                        PT := To_Unbounded_String ("i64");
                     end if;
                     Lo := To_Unbounded_String (Emit_Int_Const (Ctx, LoI, To_String (PT), "sml"));
                     Hi := To_Unbounded_String (Emit_Int_Const (Ctx, HiI, To_String (PT), "smh"));
                  end;
               else
                  declare
                     SR_PT, SR_Lo, SR_Hi : Unbounded_String;
                  begin
                     if Try_Load_Saved_Range (Ctx, T, SR_PT, SR_Lo, SR_Hi) then
                        PT := SR_PT;
                        Lo := SR_Lo;
                        Hi := SR_Hi;
                     else
                        Emit_Discrete_Range (Ctx, D (SM_RANGE, T), PT, Lo, Hi);
                     end if;
                  end;
               end if;
            end Get_Sc_Bounds;
         begin
            Get_Sc_Bounds (ST, T1, L1, H1);
            Get_Sc_Bounds (DT, T2, L2, H2);
            declare
               U1 : constant Boolean := Is_Unsigned_Scalar (ST, To_String (T1));
               U2 : constant Boolean := Is_Unsigned_Scalar (DT, To_String (T2));
               A1 : constant String := Emit_Int_Convert (Ctx, To_String (L1), To_String (T1), "i64", Is_Unsigned => U1);
               B1 : constant String := Emit_Int_Convert (Ctx, To_String (H1), To_String (T1), "i64", Is_Unsigned => U1);
               A2 : constant String := Emit_Int_Convert (Ctx, To_String (L2), To_String (T2), "i64", Is_Unsigned => U2);
               B2 : constant String := Emit_Int_Convert (Ctx, To_String (H2), To_String (T2), "i64", Is_Unsigned => U2);
            begin
               Emit_Check_Range_Equiv (A1, B1, A2, B2, Allow_Null_Equiv => not For_Generic);
            end;
         end;

      elsif KIND (ST) = DN_CONSTRAINED_ARRAY and then KIND (DT) = DN_CONSTRAINED_ARRAY then
         declare
            STI : constant Type_Info := Get_Type_Info (Ctx, ST);
            DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
            ND  : constant Natural := Natural'Min (STI.NDims, DTI.NDims);
         begin
            for D_I in 1 .. ND loop
               declare
                  F1, L1, F2, L2 : Unbounded_String;
               begin
                  Emit_Index_Bounds (Ctx, STI.Dims (D_I).Idx_Type, F1, L1);
                  Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, F2, L2);
                  Emit_Check_Range_Equiv (To_String (F1), To_String (L1), To_String (F2), To_String (L2),
                    Allow_Null_Equiv => not For_Generic);
               end;
            end loop;
            Emit_Subtypes_Match_Check (Ctx, STI.Elem_Type, DTI.Elem_Type, Depth + 1, For_Generic);
         end;

      elsif KIND (ST) = DN_ARRAY and then KIND (DT) = DN_ARRAY then
         declare
            STI : constant Type_Info := Get_Type_Info (Ctx, ST);
            DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
            ND  : constant Natural := Natural'Min (STI.NDims, DTI.NDims);
         begin
            for D_I in 1 .. ND loop
               Emit_Subtypes_Match_Check (Ctx, STI.Dims (D_I).Idx_Type, DTI.Dims (D_I).Idx_Type, Depth + 1, For_Generic);
            end loop;
            Emit_Subtypes_Match_Check (Ctx, STI.Elem_Type, DTI.Elem_Type, Depth + 1, For_Generic);
         end;

      elsif (KIND (ST) = DN_CONSTRAINED_ARRAY and then KIND (DT) = DN_ARRAY)
        or else (KIND (ST) = DN_ARRAY and then KIND (DT) = DN_CONSTRAINED_ARRAY)
      then
         if For_Generic then
            Emit_Always_Raise (Ctx, Prefix => "smau");
         else
            declare
               STI : constant Type_Info := Get_Type_Info (Ctx, ST);
               DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
            begin
               Emit_Subtypes_Match_Check (Ctx, STI.Elem_Type, DTI.Elem_Type, Depth + 1, For_Generic);
            end;
         end if;

      elsif KIND (ST) = DN_CONSTRAINED_RECORD and then KIND (DT) = DN_CONSTRAINED_RECORD then
         declare
            CS1 : constant TREE := D (SM_NORMALIZED_DSCRMT_S, ST);
            CS2 : constant TREE := D (SM_NORMALIZED_DSCRMT_S, DT);
         begin
            if not Is_Void_Tree (CS1) and then not Is_Void_Tree (CS2) then
               declare
                  L1 : SEQ_TYPE := LIST (CS1);
                  L2 : SEQ_TYPE := LIST (CS2);
                  E1, E2 : TREE;
                  D_I : Natural := 0;
               begin
                  while not IS_EMPTY (L1) and then not IS_EMPTY (L2) loop
                     POP (L1, E1);
                     POP (L2, E2);
                     D_I := D_I + 1;
                     declare
                        AT1 : constant TREE := (if not Is_Void_Tree (E1) and then KIND (E1) in CLASS_EXP then Subst_Tree (Ctx, D (SM_EXP_TYPE, E1)) else CONST_VOID);
                        AT2 : constant TREE := (if not Is_Void_Tree (E2) and then KIND (E2) in CLASS_EXP then Subst_Tree (Ctx, D (SM_EXP_TYPE, E2)) else CONST_VOID);
                        A1, A2 : Unbounded_String;
                        Ne     : constant String := Next_Reg (Ctx.E, "sdne");
                     begin
                        if not Try_Load_Saved_Disc_I64 (Ctx, ST, D_I, AT1, A1) then
                           declare
                              EV : constant Expr_Val := Emit_Expr (Ctx, E1);
                           begin
                              A1 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Ada_Type));
                           end;
                        end if;
                        if not Try_Load_Saved_Disc_I64 (Ctx, DT, D_I, AT2, A2) then
                           declare
                              EV : constant Expr_Val := Emit_Expr (Ctx, E2);
                           begin
                              A2 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Ada_Type));
                           end;
                        end if;
                        Emit_Inst (Ctx.E, Ne & " = cmp_ne.i64 " & To_String (A1) & ", " & To_String (A2));
                        Emit_Check_Fail_If (Ctx, Ne);
                     end;
                  end loop;
               end;
            end if;
         end;

      elsif KIND (ST) in DN_ACCESS | DN_CONSTRAINED_ACCESS
        and then KIND (DT) in DN_ACCESS | DN_CONSTRAINED_ACCESS
        and then (For_Generic or else KIND (ST) = KIND (DT))
      then
         Emit_Subtypes_Match_Check (Ctx, D (SM_DESIG_TYPE, ST), D (SM_DESIG_TYPE, DT), Depth + 1, For_Generic);

      elsif (KIND (ST) = DN_CONSTRAINED_RECORD and then KIND (DT) /= DN_CONSTRAINED_RECORD)
        or else (KIND (DT) = DN_CONSTRAINED_RECORD and then KIND (ST) /= DN_CONSTRAINED_RECORD)
        or else (KIND (ST) = DN_CONSTRAINED_ACCESS and then KIND (DT) /= DN_CONSTRAINED_ACCESS)
        or else (KIND (DT) = DN_CONSTRAINED_ACCESS and then KIND (ST) /= DN_CONSTRAINED_ACCESS)
      then
         Emit_Always_Raise (Ctx, Prefix => "smu");

      elsif KIND (ST) in DN_FLOAT | DN_FIXED and then KIND (DT) in DN_FLOAT | DN_FIXED then
         -- Compare static bounds and accuracy (c46043a/44a)
         declare
            R1 : constant TREE := D (SM_RANGE, ST);
            R2 : constant TREE := D (SM_RANGE, DT);
         begin
            if KIND (ST) = DN_FLOAT and then KIND (DT) = DN_FLOAT
              and then not Is_Void_Tree (D (SM_ACCURACY, ST)) and then not Is_Void_Tree (D (SM_ACCURACY, DT))
              and then Has_Static_Val (D (SM_ACCURACY, ST)) and then Has_Static_Val (D (SM_ACCURACY, DT))
              and then Eval_Int64 (D (SM_ACCURACY, ST)) /= Eval_Int64 (D (SM_ACCURACY, DT))
            then
               Emit_Always_Raise (Ctx, Prefix => "smfu");
               return;
            elsif KIND (ST) = DN_FIXED and then KIND (DT) = DN_FIXED
              and then ((Fixed_Delta (ST) > 0.0 and then Fixed_Delta (DT) > 0.0
                         and then Fixed_Delta (ST) /= Fixed_Delta (DT))
                        or else (Fixed_Small (ST) > 0.0 and then Fixed_Small (DT) > 0.0
                                 and then Fixed_Small (ST) /= Fixed_Small (DT)))
            then
               Emit_Always_Raise (Ctx, Prefix => "smxu");
               return;
            end if;
            if not Is_Void_Tree (R1) and then KIND (R1) = DN_RANGE
              and then not Is_Void_Tree (R2) and then KIND (R2) = DN_RANGE
              and then R1 /= R2
            then
               declare
                  procedure Get_Real_Bounds (T_Node : TREE; R_Node : TREE; VL, VH : out Expr_Val) is
                     SR_PT, L0, H0 : Unbounded_String;
                  begin
                     if Try_Load_Saved_Range (Ctx, T_Node, SR_PT, L0, H0) then
                        VL.Kind := EK_Scalar; VL.Pir_Type := SR_PT; VL.Ada_Type := T_Node; VL.Align := (if To_String (SR_PT) = "f32" then 4 else 8);
                        VL.Reg  := L0;
                        VH.Kind := EK_Scalar; VH.Pir_Type := SR_PT; VH.Ada_Type := T_Node; VH.Align := VL.Align;
                        VH.Reg  := H0;
                        return;
                     end if;
                     VL := Emit_Expr (Ctx, D (AS_EXP1, R_Node), T_Node);
                     VH := Emit_Expr (Ctx, D (AS_EXP2, R_Node), T_Node);
                  end Get_Real_Bounds;
                  V1L, V1H, V2L, V2H : Expr_Val;
               begin
                  Get_Real_Bounds (ST, R1, V1L, V1H);
                  Get_Real_Bounds (DT, R2, V2L, V2H);
                  if KIND (ST) = DN_FLOAT then
                     declare
                        A1 : constant String := Emit_Scalar_Coerce (Ctx, To_String (V1L.Reg), To_String (V1L.Pir_Type), "f64");
                        B1 : constant String := Emit_Scalar_Coerce (Ctx, To_String (V1H.Reg), To_String (V1H.Pir_Type), "f64");
                        A2 : constant String := Emit_Scalar_Coerce (Ctx, To_String (V2L.Reg), To_String (V2L.Pir_Type), "f64");
                        B2 : constant String := Emit_Scalar_Coerce (Ctx, To_String (V2H.Reg), To_String (V2H.Pir_Type), "f64");
                     begin
                        Emit_Check_Range_Equiv (A1, B1, A2, B2, Is_Float => True);
                     end;
                  else
                     declare
                        function To_Fixed_I64 (EV : Expr_Val; FT_Ref : TREE) return String is
                           PT : constant String := To_String (EV.Pir_Type);
                        begin
                           if PT = "f32" or else PT = "f64" then
                              return Emit_F64_To_Fixed_Ticks (Ctx, To_String (EV.Reg), PT, FT_Ref, "i64");
                           else
                              return Emit_Int_Convert (Ctx, To_String (EV.Reg), PT, "i64",
                                Is_Unsigned => Is_Unsigned_Scalar (EV.Ada_Type, PT));
                           end if;
                        end To_Fixed_I64;
                        A1 : constant String := To_Fixed_I64 (V1L, ST);
                        B1 : constant String := To_Fixed_I64 (V1H, ST);
                        A2 : constant String := To_Fixed_I64 (V2L, DT);
                        B2 : constant String := To_Fixed_I64 (V2H, DT);
                     begin
                        Emit_Check_Range_Equiv (A1, B1, A2, B2);
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
   end Emit_Subtypes_Match_Check;

   -- Shared helper: emit a float constant safely without overflowing f32/f64 PIR immediates
   function Emit_Float_Const_Safe
     (Ctx               : in out Context;
      FV                : IEEE_Float_64;
      Pir_Ty            : String;
      Reg_Pfx           : String;
      Raise_On_Overflow : Boolean := True) return String
   is
      R       : constant String := Next_Reg (Ctx.E, Reg_Pfx);
      F32_Max : constant IEEE_Float_64 := 3.4028234663852886E+38;
      Ovf_F32 : constant Boolean := Pir_Ty = "f32" and then (not FV'Valid or else abs FV > F32_Max);
      Ovf_F64 : constant Boolean := Pir_Ty = "f64" and then not FV'Valid;
   begin
      if Ovf_F32 or else Ovf_F64 then
         if Raise_On_Overflow and then Ctx.Enable_Checks then
            Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
            Emit_Label (Ctx.E, Next_Label (Ctx.E, "flo_u"));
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
   function Emit_Static_Scalar_Value
     (Ctx         : in out Context;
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
                     Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                     Emit_Label (Ctx.E, Next_Label (Ctx.E, "fxo_u"));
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
                        Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                        Emit_Label (Ctx.E, Next_Label (Ctx.E, "nlo_u"));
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
                           Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                           Emit_Label (Ctx.E, Next_Label (Ctx.E, "nlo_u"));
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
                  if (OPT = "i8" and then ((Is_U and then (Val < 0 or else Val > 255))
                                           or else (not Is_U and then (Val < -128 or else Val > 127))))
                    or else (OPT = "i16" and then ((Is_U and then (Val < 0 or else Val > 65535))
                                                   or else (not Is_U and then (Val < -32768 or else Val > 32767))))
                    or else (OPT = "i32" and then ((Is_U and then (Val < 0 or else Val > 4294967295))
                                                   or else (not Is_U and then (Val < -2147483648 or else Val > 2147483647))))
                  then
                     if Val >= -32768 and then Val <= 32767 and then OPT = "i8" then
                        Out_PT := To_Unbounded_String ("i16");
                     elsif Val >= -2147483648 and then Val <= 2147483647 and then OPT in "i8" | "i16" then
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

   function Resolve_Storage_Pool_Info
     (Ctx          : Context;
      Raw_Type     : TREE;
      Include_Task : Boolean := False) return Storage_Pool_Info
   is
      PI  : Storage_Pool_Info;
      TS  : constant TREE := Subst_Resolve_Type (Ctx, Raw_Type);
      Cur : TREE := Base_Of_Type (Ctx, Raw_Type);

      function Kind_Allowed (T : TREE) return Boolean is
      begin
         return not Is_Void_Tree (T)
           and then (KIND (T) = DN_ACCESS or else (Include_Task and then KIND (T) = DN_TASK_SPEC));
      end Kind_Allowed;
   begin
      if Kind_Allowed (TS) and then not Is_Void_Tree (D (SM_STORAGE_SIZE, TS)) then
         PI.Found      := True;
         PI.Owner_Type := TS;
         PI.SS_Expr    := D (SM_STORAGE_SIZE, TS);
      else
         for Step in 1 .. 16 loop
            exit when not Kind_Allowed (Cur);
            if not Is_Void_Tree (D (SM_STORAGE_SIZE, Cur)) then
               PI.Found      := True;
               PI.Owner_Type := Cur;
               PI.SS_Expr    := D (SM_STORAGE_SIZE, Cur);
               exit;
            end if;
            Cur := Subst_Resolve_Type (Ctx, D (SM_DERIVED, Cur));
         end loop;
      end if;
      if PI.Found then
         declare
            Cur_N : constant TREE := D (XD_SOURCE_NAME, PI.Owner_Type);
         begin
            PI.Is_Lib_Pool := not Is_Void_Tree (Cur_N) and then Is_Library_Level (Cur_N);
            if Ctx.Pool_Used_Syms.Contains (Tree_Key (PI.Owner_Type)) then
               PI.Used_Sym := Ctx.Pool_Used_Syms.Element (Tree_Key (PI.Owner_Type));
            elsif PI.Is_Lib_Pool then
               PI.Used_Sym := To_Unbounded_String ("@ada_pool_used__" & Qualified_Ada_Name (Cur_N));
            else
               PI.Used_Sym := To_Unbounded_String ("@ada_pool_used_" & Tree_Key_Str (PI.Owner_Type) & To_String (Ctx.Gen_Inst_Tag));
            end if;
            if PI.Is_Lib_Pool then
               PI.SS_Sym := To_Unbounded_String ("@ada_ssz__" & Qualified_Ada_Name (Cur_N));
            end if;
         end;
      end if;
      return PI;
   end Resolve_Storage_Pool_Info;

   function Emit_Pool_Used_Ptr
     (Ctx : in out Context;
      PI  : Storage_Pool_Info) return String
   is
      OK : constant Unsigned_32 := Tree_Key (PI.Owner_Type);
   begin
      if not PI.Is_Lib_Pool and then Ctx.Pool_Used_Locals.Contains (OK) then
         declare
            PE : constant Saved_Expr_Info := Ctx.Pool_Used_Locals.Element (OK);
         begin
            if PE.Owner_Subp = Ctx.Cur_Subp_Key and then Length (PE.Ptr_Reg) > 0 then
               return To_String (PE.Ptr_Reg);
            elsif PE.Cap_Slot > 0 then
               declare
                  SP : constant String := Emit_Captured_Slot_Ptr (Ctx, PE.Owner_Subp, Integer (PE.Cap_Slot));
               begin
                  if SP /= "0" then
                     declare
                        LP : constant String := Next_Reg (Ctx.E, "pulp");
                     begin
                        Emit_Inst (Ctx.E, LP & " = load.ptr " & SP & ", align 8");
                        return LP;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
      declare
         PSym : constant String := To_String (PI.Used_Sym);
         UP   : constant String := Next_Reg (Ctx.E, "pup");
      begin
         if PI.Is_Lib_Pool then
            Add_Global_Decl (Ctx.E, PSym, "extern " & PSym & " = global i64, align 8");
         else
            Add_Global_Decl (Ctx.E, PSym, PSym & " = global i64 = 0, align 8");
         end if;
         Emit_Inst (Ctx.E, UP & " = addr " & PSym);
         return UP;
      end;
   end Emit_Pool_Used_Ptr;

   function Emit_Load_Storage_Size_I64
     (Ctx         : in out Context;
      PI          : Storage_Pool_Info;
      Target_Type : TREE := CONST_VOID) return String
   is
   begin
      if PI.Is_Lib_Pool and then Length (PI.SS_Sym) > 0
        and then not Ctx.Saved_Expr_Vals.Contains (Tree_Key (PI.SS_Expr))
        and then not Has_Static_Val (Safe_SM_Value (PI.SS_Expr))
      then
         declare
            SSym : constant String := To_String (PI.SS_Sym);
            SGA  : constant String := Next_Reg (Ctx.E, "sspa");
            SGV  : constant String := Next_Reg (Ctx.E, "sspv");
         begin
            Add_Global_Decl (Ctx.E, SSym, "extern " & SSym & " = global i64, align 8");
            Emit_Inst (Ctx.E, SGA & " = addr " & SSym);
            Emit_Inst (Ctx.E, SGV & " = load.i64 " & SGA & ", align 8");
            return SGV;
         end;
      else
         declare
            LV : constant Expr_Val := Emit_Expr (Ctx, PI.SS_Expr, Target_Type);
         begin
            return Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), LV.Ada_Type);
         end;
      end if;
   end Emit_Load_Storage_Size_I64;

   function Is_Shared_Def (Ctx : Context; Def_In : TREE) return Boolean is
      Def : TREE := Canonical_Def (Subst_Tree (Ctx, Def_In));
   begin
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Def);
         if Ctx.Vars.Contains (Tree_Key (Def)) and then Ctx.Vars.Element (Tree_Key (Def)).Is_Shared then
            return True;
         end if;
         if KIND (Def) = DN_VARIABLE_ID and then DB (SM_IS_SHARED, Def) then
            return True;
         end if;
         if KIND (Def) in DN_VARIABLE_ID | DN_CONSTANT_ID
           and then DB (SM_RENAMES_OBJ, Def)
           and then not Is_Void_Tree (D (SM_INIT_EXP, Def))
         then
            return Is_Shared_Object (Ctx, D (SM_INIT_EXP, Def));
         end if;
         return False;
      end loop;
      return False;
   end Is_Shared_Def;

   function Is_Shared_Object (Ctx : Context; Node : TREE) return Boolean is
      Cur : TREE := Node;
   begin
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         if KIND (Cur) = DN_PARENTHESIZED or else KIND (Cur) = DN_CONVERSION then
            Cur := D (AS_EXP, Cur);
         elsif KIND (Cur) = DN_SELECTED then
            declare
               Des : TREE := D (AS_DESIGNATOR, Cur);
               Def : TREE;
            begin
               while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
                  Des := D (AS_DESIGNATOR, Des);
               end loop;
               Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
               if not Is_Void_Tree (Def) and then KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID then
                  Cur := Des;
               else
                  return False;
               end if;
            end;
         elsif KIND (Cur) = DN_USED_OBJECT_ID or else KIND (Cur) = DN_USED_NAME_ID then
            return Is_Shared_Def (Ctx, Get_Name_Defn (Cur));
         else
            return False;
         end if;
      end loop;
      return False;
   end Is_Shared_Object;

   function Is_Slice_Renaming_Expr
     (Ctx   : in out Context;
      Ren_E : TREE;
      ATy   : TREE) return Boolean
   is
      TI : constant Type_Info := Get_Type_Info (Ctx, ATy);
      Cur : TREE := Ren_E;
   begin
      if TI.Kind = TK_Unconstrained_Array
        or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
      then
         return True;
      end if;
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         case KIND (Cur) is
            when DN_PARENTHESIZED =>
               Cur := D (AS_EXP, Cur);
            when DN_SLICE | DN_STRING_LITERAL =>
               return True;
            when DN_CONVERSION =>
               declare
                  CTI : constant Type_Info := Get_Type_Info (Ctx, Subst_Tree (Ctx, D (SM_EXP_TYPE, Cur)));
               begin
                  return CTI.Kind in TK_Constrained_Array | TK_Unconstrained_Array;
               end;
            when DN_ALL =>
               declare
                  Pfx_E : constant TREE := D (AS_NAME, Cur);
                  Pfx_T : constant TREE :=
                    (if not Is_Void_Tree (Pfx_E) and then KIND (Pfx_E) in CLASS_EXP
                     then Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E))
                     else CONST_VOID);
               begin
                  return not Is_Void_Tree (Pfx_T) and then Is_Access_To_Uncon_Array (Ctx, Pfx_T);
               end;
            when DN_FUNCTION_CALL | DN_NULLARY_CALL | DN_AGGREGATE =>
               declare
                  CTI : constant Type_Info := Get_Type_Info (Ctx, Subst_Tree (Ctx, D (SM_EXP_TYPE, Cur)));
               begin
                  return CTI.Kind = TK_Unconstrained_Array
                    or else (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic);
               end;
            when DN_SELECTED =>
               declare
                  Des : TREE := D (AS_DESIGNATOR, Cur);
                  Def : TREE;
               begin
                  while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
                     Des := D (AS_DESIGNATOR, Des);
                  end loop;
                  Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
                  if Is_Void_Tree (Def) then
                     return False;
                  elsif KIND (Def) in DN_COMPONENT_ID | DN_DISCRIMINANT_ID then
                     declare
                        CTI : constant Type_Info := Get_Type_Info (Ctx, Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def)));
                     begin
                        return CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic;
                     end;
                  else
                     Cur := Des;
                  end if;
               end;
            when DN_INDEXED =>
               declare
                  CTI : constant Type_Info := Get_Type_Info (Ctx, Subst_Tree (Ctx, D (SM_EXP_TYPE, Cur)));
               begin
                  return CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic;
               end;
            when DN_USED_OBJECT_ID | DN_USED_NAME_ID =>
               declare
                  Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Cur)));
               begin
                  if Is_Void_Tree (Def) then
                     return False;
                  end if;
                  if KIND (Def) in DN_VARIABLE_ID | DN_CONSTANT_ID
                    and then DB (SM_RENAMES_OBJ, Def)
                    and then not Is_Void_Tree (D (SM_INIT_EXP, Def))
                  then
                     Cur := D (SM_INIT_EXP, Def);
                  elsif KIND (Def) in CLASS_OBJECT_NAME then
                     declare
                        OTI : constant Type_Info := Get_Type_Info (Ctx, Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def)));
                     begin
                        return OTI.Kind = TK_Unconstrained_Array
                          or else (OTI.Kind = TK_Constrained_Array and then OTI.Is_Dynamic);
                     end;
                  else
                     return False;
                  end if;
               end;
            when others =>
               return False;
         end case;
      end loop;
      return False;
   end Is_Slice_Renaming_Expr;

   procedure Emit_Deref_Access_Val
     (Ctx              : in out Context;
      Val              : in out Expr_Val;
      Pfx_Node         : TREE;
      Unpack_Uncon_Arr : Boolean := True)
   is
      Pfx_T : constant TREE := Subst_Resolve_Type (Ctx, Val.Ada_Type);
   begin
      if not Is_Access_Type (Pfx_T) then
         return;
      end if;
      if Val.Kind = EK_Addr then
         declare
            LP : constant String := Next_Reg (Ctx.E, "ap");
         begin
            if Is_Shared_Object (Ctx, Pfx_Node) then
               Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (Val.Reg) & ", align 8 [volatile]");
               Emit_Inst (Ctx.E, "fence [seq_cst]");
            else
               Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (Val.Reg) & ", align 8");
            end if;
            Val.Reg := To_Unbounded_String (LP);
         end;
      end if;
      Emit_Null_Check (Ctx, To_String (Val.Reg));
      declare
         Des_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T));
      begin
         if Unpack_Uncon_Arr and then Is_Access_To_Uncon_Array (Ctx, Pfx_T) then
            Emit_Unpack_Arr_Desc (Ctx, To_String (Val.Reg), Des_T, Val);
         else
            Val.Ada_Type := Des_T;
         end if;
      end;
   end Emit_Deref_Access_Val;

   function Emit_Composite_Conversion
     (Ctx : in out Context;
      Src : Expr_Val;
      ET  : TREE) return Expr_Val
   is
      ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
      Res : Expr_Val;
   begin
      if ETI.Kind = TK_Constrained_Array or else ETI.Kind = TK_Unconstrained_Array then
         declare
            STI_C  : constant Type_Info := Get_Type_Info (Ctx, Src.Ada_Type);
            ND     : constant Natural := Natural'Max (1, Natural'Min (ETI.NDims, Max_Array_Dims));
            SF, SL : Str_Array_4;
         begin
            Emit_Subtypes_Match_Check (Ctx, STI_C.Elem_Type, ETI.Elem_Type);
            for D_I in 1 .. ND loop
               Get_Array_Dim_Bounds (Ctx, Src, D_I, SF (D_I), SL (D_I));
            end loop;
            Res          := Src;
            Res.Kind     := EK_Slice;
            Res.Ada_Type := ET;
            Res.NDims    := ND;
            if ETI.Kind = TK_Constrained_Array then
               declare
                  Tgt : Expr_Val;
               begin
                  Tgt.Kind := EK_Slice; Tgt.Ada_Type := ET; Tgt.NDims := ND;
                  for D_I in 1 .. ND loop
                     Emit_Index_Bounds (Ctx, ETI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
                  end loop;
                  Emit_Array_Length_Check (Ctx, Tgt, Src, ND);
                  Res.First_Regs := Tgt.First_Regs;
                  Res.Last_Regs  := Tgt.Last_Regs;
               end;
            else
               if Ctx.Enable_Checks then
                  -- LRM 4.6(10) / AI-00313 (c46043b, c64103c): check each dimension independently;
                  -- bounds always belong to target index base type, and for every non-null dimension
                  -- (SF <= SL) bounds must belong to target index subtype!
                  for D_I in 1 .. ND loop
                     declare
                        IT  : constant TREE := ETI.Dims (D_I).Idx_Type;
                        BIT : constant TREE := Base_Type_Spec (Subst_Tree (Ctx, IT));
                     begin
                        if not Is_Void_Tree (BIT) then
                           Emit_Range_Check (Ctx, To_String (SF (D_I)), "i64", BIT);
                           Emit_Range_Check (Ctx, To_String (SL (D_I)), "i64", BIT);
                        end if;
                        Emit_Non_Null_Index_Check (Ctx, To_String (SF (D_I)), To_String (SL (D_I)), IT);
                     end;
                  end loop;
               end if;
               Res.First_Regs := SF;
               Res.Last_Regs  := SL;
            end if;
            -- LRM 4.6 / 13.6: convert representation between bit-packed and unpacked Boolean arrays
            if STI_C.Is_Bit_Packed /= ETI.Is_Bit_Packed then
               declare
                  Tot64, Byt64 : Unbounded_String;
                  AlB   : Unbounded_String;
                  Buf_U : Unbounded_String;
                  L_H   : constant String := Next_Label (Ctx.E, "pbc_h");
                  L_B   : constant String := Next_Label (Ctx.E, "pbc_b");
                  L_E   : constant String := Next_Label (Ctx.E, "pbc_e");
                  IR    : constant String := Next_Reg (Ctx.E, "pbci");
                  Cnd   : constant String := Next_Reg (Ctx.E, "pbcc");
                  Nx    : constant String := Next_Reg (Ctx.E, "pbcn");
               begin
                  Emit_Array_Byte_Size_I64 (Ctx, SF, SL, ND, 1, Tot64, Byt64, Is_Bit_Packed => ETI.Is_Bit_Packed);
                  AlB := To_Unbounded_String (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt64), 1, "pbcv"));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (AlB) & ", 1", "ptr", Buf_U);
                  Emit_Inst (Ctx.E, "memset " & To_String (Buf_U) & ", 0, " & To_String (AlB) & ", align 1");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
                  Emit_Label (Ctx.E, L_H, IR & ": i64");
                  Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & To_String (Tot64));
                  Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
                  Emit_Label (Ctx.E, L_B);
                  if STI_C.Is_Bit_Packed then
                     -- Packed -> Unpacked
                     declare
                        SI : Unbounded_String := To_Unbounded_String (IR);
                        BV : Unbounded_String;
                        DP : constant String := Next_Reg (Ctx.E, "pbdp");
                     begin
                        if Length (Src.Bit_Idx_Reg) > 0 then
                           declare
                              S2 : constant String := Next_Reg (Ctx.E, "pbs2");
                           begin
                              Emit_Inst (Ctx.E, S2 & " = add.i64 " & To_String (Src.Bit_Idx_Reg) & ", " & IR);
                              SI := To_Unbounded_String (S2);
                           end;
                        end if;
                        BV := To_Unbounded_String (Emit_Bit_Load (Ctx, To_String (Src.Reg), To_String (SI)));
                        Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (Buf_U) & ", " & IR);
                        Emit_Inst (Ctx.E, "store.i8 " & To_String (BV) & ", " & DP & ", align 1");
                     end;
                  else
                     -- Unpacked -> Packed
                     declare
                        SP : constant String := Next_Reg (Ctx.E, "pbsp");
                        SV : constant String := Next_Reg (Ctx.E, "pbsv");
                     begin
                        Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & To_String (Src.Reg) & ", " & IR);
                        Emit_Inst (Ctx.E, SV & " = load.i8 " & SP & ", align 1");
                        Emit_Bit_Store (Ctx, To_String (Buf_U), IR, SV);
                     end;
                  end if;
                  Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
                  Emit_Label (Ctx.E, L_E);
                  Res.Reg           := Buf_U;
                  Res.Align         := 1;
                  Res.Is_Bit_Packed := ETI.Is_Bit_Packed;
                  Res.Bit_Idx_Reg   := Null_Unbounded_String;
               end;
            else
               Res.Is_Bit_Packed := ETI.Is_Bit_Packed;
            end if;
            return Res;
         end;
      elsif ETI.Kind = TK_Record then
         -- LRM 13.6 / P3-6.7 / P5-R4: derived record change of representation materializes converted buffer!
         if Needs_Record_Rep_Conv (Ctx, Src.Ada_Type, ET) then
            declare
               DTI_R : constant Type_Info := Get_Type_Info (Ctx, Subst_Base_Type (Ctx, ET));
               Buf   : constant String := Emit_Alloc_Record_Rep_Copy (Ctx, ET, To_String (Src.Reg), Src.Ada_Type, Reg_Pfx => "rconv");
            begin
               Emit_Discriminant_Check (Ctx, Buf, ET, Is_Access => False);
               Res.Kind     := EK_Addr;
               Res.Reg      := To_Unbounded_String (Buf);
               Res.Pir_Type := DTI_R.Pir_Type;
               Res.Ada_Type := ET;
               Res.Align    := Natural'Max (1, DTI_R.Align);
               return Res;
            end;
         end if;
         Emit_Discriminant_Check (Ctx, To_String (Src.Reg), ET, Is_Access => False);
         Res          := Src;
         Res.Ada_Type := ET;
         return Res;
      else
         Res          := Src;
         Res.Ada_Type := ET;
         return Res;
      end if;
   end Emit_Composite_Conversion;

   function Emit_Record_Disc_Matches
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Con_Rec_T : TREE) return Unbounded_String
   is
      BT   : constant TREE := Subst_Base_Type (Ctx, Con_Rec_T);
      RTI  : constant Type_Info := Get_Type_Info (Ctx, BT);
      DS   : constant TREE := (if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then D (SM_DISCRIMINANT_S, BT) else CONST_VOID);
      ND   : constant TREE := D (SM_NORMALIZED_DSCRMT_S, Con_Rec_T);
      Acc  : Unbounded_String;
      FIdx : Natural := 0;
   begin
      if not Is_Void_Tree (DS) and then not Is_Void_Tree (ND) then
         declare
            DL  : SEQ_TYPE := LIST (DS);
            NDL : SEQ_TYPE := LIST (ND);
            DD  : TREE;
         begin
            while not IS_EMPTY (DL) and then not IS_EMPTY (NDL) loop
               POP (DL, DD);
               if KIND (DD) = DN_DSCRMT_DECL then
                  declare
                     NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                     DID : TREE;
                     CE  : TREE;
                  begin
                     while not IS_EMPTY (NS) and then not IS_EMPTY (NDL) loop
                        POP (NS, DID);
                        POP (NDL, CE);
                        declare
                           DT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DID));
                           DTI   : constant Type_Info := Get_Type_Info (Ctx, DT);
                           DK    : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Con_Rec_T, DID);
                           FP    : constant String := Next_Reg (Ctx.E, "rmp");
                           AV    : constant String := Next_Reg (Ctx.E, "rmv");
                           ER    : Unbounded_String;
                           Eq    : constant String := Next_Reg (Ctx.E, "rmq");
                        begin
                           if not Try_Load_Saved_Disc_I64 (Ctx, Con_Rec_T, FIdx + 1, DT, ER) then
                              declare
                                 EV : constant Expr_Val := Emit_Expr (Ctx, CE, DT);
                              begin
                                 ER := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Ada_Type));
                              end;
                           end if;
                           if Ctx.Fields.Contains (DK) then
                              declare
                                 FE  : constant Field_Entry := Ctx.Fields.Element (DK);
                                 FV6 : constant String := Emit_Load_Field_I64 (Ctx, Rec_Ptr, To_String (RTI.Pir_Type), FE, DT, DTI);
                              begin
                                 Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & FV6 & ", " & To_String (ER));
                              end;
                           else
                              Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (RTI.Pir_Type) & ", " & Rec_Ptr & ", " & Img (FIdx));
                              Emit_Inst (Ctx.E, AV & " = load." & To_String (DTI.Pir_Type) & " " & FP & ", align " & Img (DTI.Align));
                              Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & Emit_Widen_To_I64 (Ctx, AV, To_String (DTI.Pir_Type), DT) & ", " & To_String (ER));
                           end if;
                           if FIdx = 0 then
                              Acc := To_Unbounded_String (Eq);
                           else
                              declare
                                 A2 : constant String := Next_Reg (Ctx.E, "rma");
                              begin
                                 Emit_Inst (Ctx.E, A2 & " = and.i8 " & To_String (Acc) & ", " & Eq);
                                 Acc := To_Unbounded_String (A2);
                              end;
                           end if;
                        end;
                        FIdx := FIdx + 1;
                     end loop;
                  end;
               end if;
            end loop;
         end;
      end if;
      return Acc;
   end Emit_Record_Disc_Matches;

   -- Shared helper: resolve a bound Var_Info as either an lvalue (Load_Scalar=False)
   -- or rvalue (Load_Scalar=True), always preserving the slot's true PIR width & alignment.
   function Emit_Var_Ref
     (Ctx         : in out Context;
      V           : Var_Info;
      Def         : TREE;
      Load_Scalar : Boolean) return Expr_Val
   is
      Res    : Expr_Val;
      ATy    : constant TREE := Subst_Tree (Ctx, V.Ada_Type);
      TI     : constant Type_Info := Get_Type_Info (Ctx, ATy);
      Eff_PT : constant Unbounded_String :=
        (if TI.Kind = TK_Scalar and then not V.Is_Bitfield
           and then Length (V.Pir_Type) > 0 and then To_String (V.Pir_Type) /= "void"
         then V.Pir_Type else TI.Pir_Type);
      Eff_Al : constant Natural :=
        (if TI.Kind = TK_Scalar and then not V.Is_Bitfield and then V.Align > 0
         then V.Align else TI.Align);
   begin
      Res.Ada_Type := ATy;
      Res.Pir_Type := Eff_PT;
      Res.Align    := (if V.Align > 0 then V.Align else TI.Align);

      if V.Kind = VK_Uncon_Array_Param or else V.Kind = VK_Dyn_Array then
         Res.Kind          := EK_Slice;
         Res.Pir_Type      := To_Unbounded_String ("ptr");
         Res.NDims         := V.NDims;
         Res.Is_Bit_Packed := TI.Is_Bit_Packed;
         Res.Bit_Idx_Reg   := V.Bit_Idx_Reg;
         if V.Has_Desc and then
           (Length (V.Desc_Global) > 0
            or else (V.Owner_Subp /= 0 and then V.Owner_Subp /= Ctx.Cur_Subp_Key))
         then
            declare
               DP : Unbounded_String;
            begin
               if Length (V.Desc_Global) > 0 then
                  declare
                     GA : constant String := Next_Reg (Ctx.E, "dg");
                  begin
                     Emit_Inst (Ctx.E, GA & " = addr " & To_String (V.Desc_Global));
                     DP := To_Unbounded_String (GA);
                  end;
               else
                  DP := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
               end if;
               Emit_Unpack_Arr_Desc (Ctx, To_String (DP), ATy, Res);
               Res.Align := V.Align;
               Res.NDims := V.NDims;
            end;
         else
            Res.Reg        := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
            Res.First_Regs := V.First_Regs;
            Res.Last_Regs  := V.Last_Regs;
         end if;
         return Res;
      elsif V.Kind = VK_Param_Val then
         Res.Kind  := EK_Scalar;
         Res.Reg   := V.Pir_Name;
         Res.Align := Eff_Al;
         return Res;
      elsif V.Kind = VK_Const_Int then
         Res.Kind  := EK_Scalar;
         Res.Reg   := To_Unbounded_String (Emit_Int_Const (Ctx, V.Const_I64, To_String (Eff_PT), "ci"));
         Res.Align := Eff_Al;
         return Res;
      elsif V.Kind = VK_Const_Float then
         Res.Kind  := EK_Scalar;
         Res.Reg   := To_Unbounded_String (Emit_Float_Const_Safe (Ctx, V.Const_F64, To_String (Eff_PT), "cf"));
         Res.Align := Eff_Al;
         return Res;
      elsif Load_Scalar and then TI.Kind = TK_Scalar then
         declare
            Tgt : Scalar_Target;
         begin
            Tgt.Dst_Ptr     := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
            Tgt.Inner_T     := ATy;
            Tgt.Outer_T     := ATy;
            Tgt.Is_BF       := V.Is_Bitfield;
            Tgt.BF_FE       := V.BF_FE;
            Tgt.Is_Bit_Elem := V.Is_Bit_Elem;
            Tgt.Bit_Idx_Reg := V.Bit_Idx_Reg;
            Tgt.Inner_Pir   := (if V.Is_Bitfield or else V.Is_Bit_Elem then TI.Pir_Type else Eff_PT);
            Tgt.Inner_Al    := (if V.Is_Bit_Elem then 1 elsif V.Is_Bitfield then TI.Align else Eff_Al);
            Tgt.Is_Shared   := V.Is_Shared or else Is_Shared_Def (Ctx, Def);
            Res.Kind     := EK_Scalar;
            Res.Reg      := To_Unbounded_String (Emit_Load_Scalar_Target (Ctx, Tgt));
            Res.Pir_Type := Tgt.Inner_Pir;
            Res.Align    := Tgt.Inner_Al;
            return Res;
         end;
      else
         Res.Kind          := EK_Addr;
         Res.Reg           := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
         Res.Is_Bit_Packed := V.Is_Bit_Elem or else TI.Is_Bit_Packed;
         Res.Bit_Idx_Reg   := V.Bit_Idx_Reg;
         return Res;
      end if;
   end Emit_Var_Ref;

   function Emit_LValue (Ctx : in out Context; Node : TREE) return Expr_Val is
      Res : Expr_Val;
      K   : constant NODE_NAME := KIND (Node);
   begin
      case K is
         when DN_USED_OBJECT_ID | DN_USED_NAME_ID =>
            declare
               Raw_Def : constant TREE := D (SM_DEFN, Node);
               Def     : constant TREE := Canonical_Def (Subst_Tree (Ctx, Raw_Def));
               Key     : constant Unsigned_32 := Tree_Key (Def);
            begin
               if Ctx.Vars.Contains (Key) then
                  return Emit_Var_Ref (Ctx, Ctx.Vars.Element (Key), Def, Load_Scalar => False);
               else
                  -- External package variable from a with'd unit (never treat unbound discriminant as external global!)
                  if KIND (Def) in CLASS_TYPE_NAME | DN_TASK_BODY_ID then
                     declare
                        TTS : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Def));
                     begin
                        if Is_Task_Type (TTS) then
                           Res.Kind := EK_Scalar;
                           Res.Reg  := To_Unbounded_String (Emit_Enclosing_Task_Self_By_Key (Ctx, Tree_Key (TTS)));
                           Res.Pir_Type := To_Unbounded_String ("ptr");
                           Res.Ada_Type := TTS; Res.Align := 8;
                           return Res;
                        end if;
                     end;
                  end if;
                  if KIND (Def) not in CLASS_OBJECT_NAME or else KIND (Def) = DN_DISCRIMINANT_ID then
                     declare
                        ATy : constant TREE := (if KIND (Def) = DN_DISCRIMINANT_ID then Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def)) else CONST_VOID);
                        TI  : constant Type_Info := Get_Type_Info (Ctx, ATy);
                        R   : constant String := Next_Reg (Ctx.E, "nobj");
                     begin
                        if KIND (Def) = DN_DISCRIMINANT_ID and then TI.Kind = TK_Scalar then
                           Emit_Entry_Alloca (Ctx.E, R & " = alloca " & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
                           Emit_Inst (Ctx.E, "store." & To_String (TI.Pir_Type) & " 0, " & R & ", align " & Img (TI.Align));
                           Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ATy; Res.Align := TI.Align;
                        else
                           Emit_Inst (Ctx.E, R & " = const.ptr 0");
                           Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (R);
                           Res.Pir_Type := To_Unbounded_String ("ptr");
                           Res.Ada_Type := CONST_VOID; Res.Align := 8;
                        end if;
                        return Res;
                     end;
                  end if;
                  declare
                     ATy      : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
                     TI       : constant Type_Info := Get_Type_Info (Ctx, ATy);
                     QName    : constant String := Qualified_Ada_Name (Def);
                     Is_Ren   : constant Boolean :=
                       KIND (Def) in DN_VARIABLE_ID | DN_CONSTANT_ID and then DB (SM_RENAMES_OBJ, Def);
                     Is_DynA  : constant Boolean :=
                       TI.Kind = TK_Unconstrained_Array or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic);
                     Is_SubpP : constant Boolean := KIND (Def) in DN_IN_ID | DN_OUT_ID | DN_IN_OUT_ID;
                  begin
                     if Is_Ren then
                        declare
                           Ren_E    : constant TREE := D (SM_INIT_EXP, Def);
                           Is_Slice : constant Boolean := Is_Slice_Renaming_Expr (Ctx, Ren_E, ATy);
                        begin
                           if Is_Slice then
                              declare
                                 GSym : constant String := "@ada_rnd__" & QName;
                                 AR   : constant String := Next_Reg (Ctx.E, "erda");
                                 SK   : constant String := (if Is_Library_Level (Def) then "global " else "tls ");
                              begin
                                 Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = " & SK & "@__ada_arr_desc, align 8");
                                 Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                                 Emit_Unpack_Arr_Desc (Ctx, AR, ATy, Res);
                                 Res.Align := TI.Align;
                                 return Res;
                              end;
                           else
                              declare
                                 GSym : constant String := "@ada_rnp__" & QName;
                                 AR   : constant String := Next_Reg (Ctx.E, "erpa");
                                 LP   : constant String := Next_Reg (Ctx.E, "erpp");
                                 SK   : constant String := (if Is_Library_Level (Def) then "global " else "tls ");
                              begin
                                 Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = " & SK & "ptr, align 8");
                                 Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                                 Emit_Inst (Ctx.E, LP & " = load.ptr " & AR & ", align 8");
                                 Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (LP);
                                 Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ATy; Res.Align := TI.Align;
                                 return Res;
                              end;
                           end if;
                        end;
                     elsif Is_DynA then
                        -- External library dynamic/unconstrained array or subunit parent unconstrained-array param
                        declare
                           GSym : constant String := "@ada_g__" & QName;
                           AR   : constant String := Next_Reg (Ctx.E, "egda");
                           SK   : constant String := (if Is_Library_Level (Def) then "global " else "tls ");
                        begin
                           Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = " & SK & "@__ada_arr_desc, align 8");
                           Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                           Emit_Unpack_Arr_Desc (Ctx, AR, ATy, Res);
                           Res.Align := TI.Align;
                           return Res;
                        end;
                     elsif Is_SubpP and then (TI.Kind = TK_Record or else TI.Kind = TK_Constrained_Array) then
                        -- Subunit accessing parent subprogram's composite formal parameter (exported tls ptr display)
                        declare
                           GSym : constant String := "@ada_g__" & QName;
                           AR   : constant String := Next_Reg (Ctx.E, "egpa");
                           LP   : constant String := Next_Reg (Ctx.E, "egpp");
                        begin
                           Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = tls ptr, align 8");
                           Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                           Emit_Inst (Ctx.E, LP & " = load.ptr " & AR & ", align 8");
                           Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (LP);
                           Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ATy; Res.Align := TI.Align;
                           return Res;
                        end;
                     elsif KIND (Def) in DN_VARIABLE_ID | DN_CONSTANT_ID
                       and then not Is_Void_Tree (D (SM_ADDRESS, Def))
                     then
                        -- External library object with explicit `for X use at Addr;` clause
                        declare
                           GSym : constant String := "@ada_aptr__" & QName;
                           AR   : constant String := Next_Reg (Ctx.E, "egaa");
                           LP   : constant String := Next_Reg (Ctx.E, "egap");
                        begin
                           Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = global ptr, align 8");
                           Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                           Emit_Inst (Ctx.E, LP & " = load.ptr " & AR & ", align 8");
                           Res.Kind     := EK_Addr;
                           Res.Reg      := To_Unbounded_String (LP);
                           Res.Pir_Type := TI.Pir_Type;
                           Res.Ada_Type := ATy;
                           Res.Align    := TI.Align;
                           return Res;
                        end;
                     else
                        declare
                           GSym : constant String := "@ada_g__" & QName;
                           AR   : constant String := Next_Reg (Ctx.E, "ega");
                           SK   : constant String := (if Is_Library_Level (Def) then "global " else "tls ");
                        begin
                           Add_Global_Decl (Ctx.E, GSym,
                             "extern " & GSym & " = " & SK & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
                           Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                           Res.Kind     := EK_Addr;
                           Res.Reg      := To_Unbounded_String (AR);
                           Res.Pir_Type := TI.Pir_Type;
                           Res.Ada_Type := ATy;
                           Res.Align    := TI.Align;
                           return Res;
                        end;
                     end if;
                  end;
               end if;
            end;

         when DN_SELECTED =>
            declare
               Pfx   : constant TREE := D (AS_NAME, Node);
               Des   : TREE := D (AS_DESIGNATOR, Node);
               Def   : TREE;
            begin
               while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
                  Des := D (AS_DESIGNATOR, Des);
               end loop;
               Def := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Des)));
               -- Package.Object?
               if KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID then
                  return Emit_LValue (Ctx, Des);
               end if;
               -- Record component access (with implicit access dereference if Pfx is access type!)
               declare
                  Base_LV : Expr_Val := Emit_LValue (Ctx, Pfx);
                  Rec_Ptr : Unbounded_String;
                  Rec_T   : TREE;
               begin
                  Emit_Deref_Access_Val (Ctx, Base_LV, Pfx, Unpack_Uncon_Arr => False);
                  Rec_Ptr := Base_LV.Reg;
                  Rec_T   := Subst_Resolve_Type (Ctx, Base_LV.Ada_Type);
                  declare
                     RTI : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                     CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
                     CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                     FP  : Unbounded_String;
                  begin
                     declare
                        Use_CK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Def);
                     begin
                     if Ctx.Fields.Contains (Use_CK) then
                        declare
                           FE : constant Field_Entry := Ctx.Fields.Element (Use_CK);
                        begin
                           -- LRM 4.1.3(16) (c41304b): check active discriminant matches variant containing Def!
                           if FE.In_Union and then Ctx.Enable_Checks then
                              Emit_Variant_Check_For_Field (Ctx, To_String (Rec_Ptr), Rec_T, Def, Use_CK);
                           end if;
                           FP := To_Unbounded_String (Emit_Field_Addr (Ctx, To_String (Rec_Ptr), To_String (RTI.Pir_Type), FE, "fp"));
                        end;
                     else
                        declare
                           FP_R : constant String := Next_Reg (Ctx.E, "fp");
                        begin
                           Emit_Inst (Ctx.E,
                             FP_R & " = field_ptr " & To_String (RTI.Pir_Type) & ", " &
                             To_String (Rec_Ptr) & ", 0");
                           FP := To_Unbounded_String (FP_R);
                        end;
                     end if;
                     if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic then
                        -- Embedded @__ada_arr_desc inside record: unpack into EK_Slice!
                        declare
                           Desc_Al : constant Natural :=
                             Natural'Max (1, Natural'Min (
                               (if Ctx.Fields.Contains (Use_CK) and then Ctx.Fields.Element (Use_CK).Has_Explicit_Offset
                                then 1 else 8),
                               Natural'Max (1, Base_LV.Align)));
                        begin
                           Emit_Unpack_Arr_Desc (Ctx, To_String (FP), CT, Res, Align => Desc_Al);
                        end;
                        return Res;
                     end if;
                     declare
                        Out_Align : Natural := CTI.Align;
                     begin
                        if Ctx.Fields.Contains (Use_CK) then
                           Out_Align := Explicit_Field_Align (Ctx.Fields.Element (Use_CK), CTI.Align);
                        end if;
                        Out_Align := Natural'Max (1, Natural'Min (Out_Align, Natural'Max (1, Base_LV.Align)));
                        Res.Kind     := EK_Addr;
                        Res.Reg      := FP;
                        Res.Pir_Type := CTI.Pir_Type;
                        Res.Ada_Type := CT;
                        Res.Align    := Out_Align;
                        Res.Rec_Ptr  := Rec_Ptr;
                        Res.Rec_Type := Rec_T;
                        return Res;
                     end;
                     end;
                  end;
               end;
            end;

         when DN_ALL =>
            declare
               Pfx   : constant Expr_Val := Emit_Expr (Ctx, D (AS_NAME, Node));
               Pfx_T : constant TREE := Subst_Resolve_Type (Ctx, Pfx.Ada_Type);
               Des_T : constant TREE :=
                 (if not Is_Void_Tree (Pfx_T) and then (KIND (Pfx_T) = DN_ACCESS or else KIND (Pfx_T) = DN_CONSTRAINED_ACCESS)
                  then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T))
                  else CONST_VOID);
               DTI   : constant Type_Info := Get_Type_Info (Ctx, Des_T);
            begin
               Emit_Null_Check (Ctx, To_String (Pfx.Reg));
               if Is_Access_To_Uncon_Array (Ctx, Pfx_T) then
                  Emit_Unpack_Arr_Desc (Ctx, To_String (Pfx.Reg), Des_T, Res);
                  return Res;
               end if;
               Res.Kind     := EK_Addr;
               Res.Reg      := Pfx.Reg;
               Res.Pir_Type := DTI.Pir_Type;
               Res.Ada_Type := Des_T;
               Res.Align    := DTI.Align;
               return Res;
            end;

         when DN_INDEXED =>
            declare
               Pfx_Node : constant TREE := D (AS_NAME, Node);
               Arr_Val  : Expr_Val;
               Arr_Ptr  : Unbounded_String;
               Arr_T    : TREE;
            begin
               if KIND (Pfx_Node) = DN_FUNCTION_CALL
                 or else KIND (Pfx_Node) = DN_NULLARY_CALL
                 or else KIND (Pfx_Node) = DN_SLICE
               then
                  Arr_Val := Emit_Expr (Ctx, Pfx_Node);
               else
                  Arr_Val := Emit_LValue (Ctx, Pfx_Node);
               end if;
               Emit_Deref_Access_Val (Ctx, Arr_Val, Pfx_Node, Unpack_Uncon_Arr => True);
               Arr_Ptr := Arr_Val.Reg;
               Arr_T   := Subst_Resolve_Type (Ctx, Arr_Val.Ada_Type);

               declare
                  ATI     : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
                  ETI     : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
                  Exps    : SEQ_TYPE := LIST (D (AS_EXP_S, Node));
                  Exp_N   : TREE;
                  Dim     : Natural := 0;
                  Cur_Ptr : Unbounded_String := Arr_Ptr;
                  Bit_Acc : Unbounded_String :=
                    (if Length (Arr_Val.Bit_Idx_Reg) > 0 then Arr_Val.Bit_Idx_Reg else Null_Unbounded_String);
                  Flat    : Unbounded_String;
               begin
                  while not IS_EMPTY (Exps) loop
                     POP (Exps, Exp_N);
                     Dim := Dim + 1;
                     declare
                        IV    : constant Expr_Val := Emit_Expr (Ctx, Exp_N);
                        IV_U  : constant Boolean := Is_Unsigned_Scalar (IV.Ada_Type, To_String (IV.Pir_Type));
                        I64   : constant String := Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "i64", Is_Unsigned => IV_U);
                        F_Reg : Unbounded_String;
                        L_Reg : Unbounded_String;
                        Off64 : constant String := Next_Reg (Ctx.E, "ioff64");
                     begin
                        Get_Array_Dim_Bounds (Ctx, Arr_Val, Dim, F_Reg, L_Reg);
                        declare
                           Skip_Chk : Boolean := not Ctx.Enable_Checks;
                        begin
                           if not Skip_Chk and then Arr_Val.Kind /= EK_Slice
                             and then Dim <= ATI.NDims and then ATI.Dims (Dim).Is_Static
                           then
                              if Has_Static_Val (Safe_SM_Value (Exp_N)) then
                                 declare
                                    SV : constant Integer_64 := Eval_Int64 (Safe_SM_Value (Exp_N));
                                 begin
                                    if SV >= ATI.Dims (Dim).First and then SV <= ATI.Dims (Dim).Last then
                                       Skip_Chk := True;
                                    end if;
                                 end;
                              elsif KIND (Exp_N) = DN_USED_OBJECT_ID then
                                 declare
                                    DK : constant Unsigned_32 := Tree_Key (Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Exp_N))));
                                 begin
                                    if Ctx.Vars.Contains (DK) then
                                       declare
                                          IVar : constant Var_Info := Ctx.Vars.Element (DK);
                                       begin
                                          if IVar.Has_Static_Rng
                                            and then IVar.Rng_Lo >= ATI.Dims (Dim).First
                                            and then IVar.Rng_Hi <= ATI.Dims (Dim).Last
                                          then
                                             Skip_Chk := True;
                                          end if;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end if;
                           if not Skip_Chk then
                              Emit_I64_Bounds_Check (Ctx, I64, To_String (F_Reg), To_String (L_Reg));
                           end if;
                           Emit_Inst (Ctx.E, Off64 & " = sub.i64 " & I64 & ", " & To_String (F_Reg));
                        end;
                        if Dim < ATI.NDims then
                           -- Advance base pointer (or bit offset for bit-packed Boolean arrays) by row stride
                           declare
                              All_St : Boolean := True;
                              Prod   : Unsigned_64 := 1;
                           begin
                              for Sub_D in Dim + 1 .. ATI.NDims loop
                                 if ATI.Dims (Sub_D).Is_Static then
                                    if ATI.Dims (Sub_D).Last >= ATI.Dims (Sub_D).First then
                                       declare
                                          Diff : constant Unsigned_64 :=
                                            Unsigned_64'Mod (ATI.Dims (Sub_D).Last) - Unsigned_64'Mod (ATI.Dims (Sub_D).First);
                                       begin
                                          if Diff >= Unsigned_64 (Integer_64'Last) then
                                             All_St := False;
                                          else
                                             declare
                                                Span : constant Unsigned_64 := Diff + 1;
                                             begin
                                                if Prod > Unsigned_64 (Integer_64'Last) / Span then
                                                   All_St := False;
                                                else
                                                   Prod := Prod * Span;
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    else
                                       Prod := 0;
                                    end if;
                                 else
                                    All_St := False;
                                 end if;
                              end loop;
                              if All_St then
                                 declare
                                    R_Off : constant String := Next_Reg (Ctx.E, "roff");
                                 begin
                                    Emit_Inst (Ctx.E, R_Off & " = mul.i64 " & Off64 & ", " & Img (Long_Long_Integer (Prod)));
                                    if ATI.Is_Bit_Packed then
                                       if Length (Bit_Acc) = 0 then
                                          Bit_Acc := To_Unbounded_String (R_Off);
                                       else
                                          declare
                                             BA2 : constant String := Next_Reg (Ctx.E, "bacc");
                                          begin
                                             Emit_Inst (Ctx.E, BA2 & " = add.i64 " & To_String (Bit_Acc) & ", " & R_Off);
                                             Bit_Acc := To_Unbounded_String (BA2);
                                          end;
                                       end if;
                                    else
                                       Cur_Ptr := To_Unbounded_String (Emit_Elem_Ptr (Ctx, ETI, To_String (Cur_Ptr), R_Off));
                                    end if;
                                 end;
                              else
                                 declare
                                    S_Acc : Unbounded_String := To_Unbounded_String (Off64);
                                 begin
                                    for Sub_D in Dim + 1 .. ATI.NDims loop
                                       declare
                                          SF, SL : Unbounded_String;
                                          L6 : Unbounded_String;
                                          Ml : constant String := Next_Reg (Ctx.E, "fmul");
                                       begin
                                          Get_Array_Dim_Bounds (Ctx, Arr_Val, Sub_D, SF, SL);
                                          L6 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
                                          Emit_Inst (Ctx.E, Ml & " = mul.i64 " & To_String (S_Acc) & ", " & To_String (L6));
                                          S_Acc := To_Unbounded_String (Ml);
                                       end;
                                    end loop;
                                    if ATI.Is_Bit_Packed then
                                       if Length (Bit_Acc) = 0 then
                                          Bit_Acc := S_Acc;
                                       else
                                          declare
                                             BA2 : constant String := Next_Reg (Ctx.E, "bacc");
                                          begin
                                             Emit_Inst (Ctx.E, BA2 & " = add.i64 " & To_String (Bit_Acc) & ", " & To_String (S_Acc));
                                             Bit_Acc := To_Unbounded_String (BA2);
                                          end;
                                       end if;
                                    else
                                       Cur_Ptr := To_Unbounded_String (Emit_Elem_Ptr (Ctx, ETI, To_String (Cur_Ptr), To_String (S_Acc)));
                                    end if;
                                 end;
                              end if;
                           end;
                        else
                           Flat := To_Unbounded_String (Off64);
                        end if;
                     end;
                  end loop;

                  if ATI.Is_Bit_Packed then
                     declare
                        Fin_Bit : Unbounded_String := Flat;
                     begin
                        if Length (Bit_Acc) > 0 then
                           declare
                              BF : constant String := Next_Reg (Ctx.E, "bfin");
                           begin
                              Emit_Inst (Ctx.E, BF & " = add.i64 " & To_String (Bit_Acc) & ", " & To_String (Flat));
                              Fin_Bit := To_Unbounded_String (BF);
                           end;
                        end if;
                        Res.Kind          := EK_Addr;
                        Res.Reg           := Cur_Ptr;
                        Res.Pir_Type      := ETI.Pir_Type;
                        Res.Ada_Type      := ATI.Elem_Type;
                        Res.Align         := 1;
                        Res.Is_Bit_Packed := True;
                        Res.Bit_Idx_Reg   := Fin_Bit;
                        return Res;
                     end;
                  end if;

                  declare
                     EP : constant String := Emit_Elem_Ptr (Ctx, ETI, To_String (Cur_Ptr), To_String (Flat));
                  begin
                     if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then
                        Emit_Unpack_Arr_Desc (Ctx, EP, ATI.Elem_Type, Res, Align => Natural'Max (1, Natural'Min (8, Arr_Val.Align)));
                        return Res;
                     end if;
                     Res.Kind     := EK_Addr;
                     Res.Reg      := To_Unbounded_String (EP);
                     Res.Pir_Type := ETI.Pir_Type;
                     Res.Ada_Type := ATI.Elem_Type;
                     Res.Align    := Natural'Max (1, Natural'Min (ETI.Align, Natural'Max (1, Arr_Val.Align)));
                     return Res;
                  end;
               end;
            end;

         when DN_SLICE =>
            declare
               Pfx_Node : constant TREE := D (AS_NAME, Node);
               Pfx_Val  : Expr_Val;
               Arr_Ptr  : Unbounded_String;
               Arr_T    : TREE;
               Rng_T, Lo_R, Hi_R : Unbounded_String;
               AF_R, AL_R : Unbounded_String;
            begin
               if KIND (Pfx_Node) = DN_FUNCTION_CALL
                 or else KIND (Pfx_Node) = DN_NULLARY_CALL
                 or else KIND (Pfx_Node) = DN_SLICE
               then
                  Pfx_Val := Emit_Expr (Ctx, Pfx_Node);
               else
                  Pfx_Val := Emit_LValue (Ctx, Pfx_Node);
               end if;
               Emit_Deref_Access_Val (Ctx, Pfx_Val, Pfx_Node, Unpack_Uncon_Arr => True);
               Arr_Ptr := Pfx_Val.Reg;
               Arr_T   := Subst_Resolve_Type (Ctx, Pfx_Val.Ada_Type);
               declare
                  ATI : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
                  ETI : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
                  DR_S : constant TREE := D (AS_DISCRETE_RANGE, Node);
                  Rng_Ada_T : TREE := (if ATI.NDims >= 1 then ATI.Dims (1).Idx_Type else CONST_VOID);
               begin
               if not Is_Void_Tree (DR_S) then
                  if KIND (DR_S) = DN_RANGE and then not Is_Void_Tree (D (AS_EXP1, DR_S))
                    and then KIND (D (AS_EXP1, DR_S)) in CLASS_EXP
                  then
                     Rng_Ada_T := Subst_Tree (Ctx, D (SM_EXP_TYPE, D (AS_EXP1, DR_S)));
                  elsif KIND (DR_S) = DN_DISCRETE_SUBTYPE then
                     declare
                        SI : constant TREE := D (AS_SUBTYPE_INDICATION, DR_S);
                        Def : constant TREE := (if not Is_Void_Tree (SI) and then KIND (SI) = DN_SUBTYPE_INDICATION
                                                then Get_Name_Defn (D (AS_NAME, SI))
                                                else Get_Name_Defn (SI));
                     begin
                        if not Is_Void_Tree (Def) and then KIND (Def) in CLASS_TYPE_NAME then
                           Rng_Ada_T := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Def));
                        end if;
                     end;
                  end if;
               end if;
               Emit_Discrete_Range (Ctx, DR_S, Rng_T, Lo_R, Hi_R);
               declare
                  Lo64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Rng_T), Rng_Ada_T);
                  Hi64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Rng_T), Rng_Ada_T);
               begin
                  Get_Array_Dim_Bounds (Ctx, Pfx_Val, 1, AF_R, AL_R);

                  if Ctx.Enable_Checks then
                     -- Non-empty slice check in 64-bit signed space
                     declare
                        Non_Empty : constant String := Next_Reg (Ctx.E, "sne");
                        C1        : constant String := Next_Reg (Ctx.E, "slo");
                        C2        : constant String := Next_Reg (Ctx.E, "shi");
                        Oob       : constant String := Next_Reg (Ctx.E, "soob");
                        Bad       : constant String := Next_Reg (Ctx.E, "sbad");
                     begin
                        Emit_Inst (Ctx.E, Non_Empty & " = cmp_le_s.i64 " & Lo64 & ", " & Hi64);
                        Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & Lo64 & ", " & To_String (AF_R));
                        Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i64 " & Hi64 & ", " & To_String (AL_R));
                        Emit_Inst (Ctx.E, Oob & " = or.i8 " & C1 & ", " & C2);
                        Emit_Inst (Ctx.E, Bad & " = and.i8 " & Non_Empty & ", " & Oob);
                        Emit_Check_Fail_If (Ctx, Bad);
                     end;
                  end if;

                  declare
                     Off64 : constant String := Next_Reg (Ctx.E, "soff64");
                  begin
                     Emit_Inst (Ctx.E, Off64 & " = sub.i64 " & Lo64 & ", " & To_String (AF_R));
                     if ATI.Is_Bit_Packed then
                        declare
                           Bit_Off : Unbounded_String := To_Unbounded_String (Off64);
                        begin
                           if Length (Pfx_Val.Bit_Idx_Reg) > 0 then
                              declare
                                 BO2 : constant String := Next_Reg (Ctx.E, "sbo2");
                              begin
                                 Emit_Inst (Ctx.E, BO2 & " = add.i64 " & To_String (Pfx_Val.Bit_Idx_Reg) & ", " & Off64);
                                 Bit_Off := To_Unbounded_String (BO2);
                              end;
                           end if;
                           Res.Kind           := EK_Slice;
                           Res.Reg            := Pfx_Val.Reg;
                           Res.Pir_Type       := To_Unbounded_String ("ptr");
                           Res.Ada_Type       := Base_Type_Spec (Arr_T);
                           Res.Align          := 1;
                           Res.NDims          := 1;
                           Res.First_Regs (1) := To_Unbounded_String (Lo64);
                           Res.Last_Regs (1)  := To_Unbounded_String (Hi64);
                           Res.Is_Bit_Packed  := True;
                           Res.Bit_Idx_Reg    := Bit_Off;
                           return Res;
                        end;
                     end if;
                     declare
                        SP2 : constant String := Emit_Elem_Ptr (Ctx, ETI, To_String (Pfx_Val.Reg), Off64);
                     begin
                        Res.Kind           := EK_Slice;
                        Res.Reg            := To_Unbounded_String (SP2);
                        Res.Pir_Type       := To_Unbounded_String ("ptr");
                        Res.Ada_Type       := Base_Type_Spec (Arr_T);
                        Res.Align          := Natural'Max (1, Natural'Min (ETI.Align, Natural'Max (1, Pfx_Val.Align)));
                        Res.NDims          := 1;
                        Res.First_Regs (1) := To_Unbounded_String (Lo64);
                        Res.Last_Regs (1)  := To_Unbounded_String (Hi64);
                        return Res;
                     end;
                  end;
               end;
               end;
            end;

         when DN_PARENTHESIZED =>
            return Emit_LValue (Ctx, D (AS_EXP, Node));

         when DN_CONVERSION =>
            -- View conversion on composite/array lvalue (LRM 4.6 / 6.4.1)
            declare
               ET  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
            begin
               -- Avoid double-evaluating AS_EXP for non-composite conversions!
               if ETI.Kind not in TK_Constrained_Array | TK_Unconstrained_Array | TK_Record then
                  return Emit_Expr (Ctx, Node);
               end if;
               declare
                  Inner : constant Expr_Val := Emit_LValue (Ctx, D (AS_EXP, Node));
               begin
                  return Emit_Composite_Conversion (Ctx, Inner, ET);
               end;
            end;

         when others =>
            return Emit_Expr (Ctx, Node);
      end case;
   end Emit_LValue;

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
        and then not Is_Void_Tree (Cg_Expr.Composite.Find_Enum_Rep_Type (Ctx, Comp_Type));
   end Uses_Bitfield_Access;

   function Lookup_Record_Field_Key
     (Ctx   : Context;
      Rec_T : TREE;
      Def   : TREE) return Unsigned_32
   is
      Use_CK : Unsigned_32 := Tree_Key (Def);
   begin
      if Ctx.Fields.Contains (Use_CK) then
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
            if Is_Void_Tree (List_Node) or else Ctx.Fields.Contains (Use_CK) then
               return;
            end if;
            L := LIST (List_Node);
            while not IS_EMPTY (L) and then not Ctx.Fields.Contains (Use_CK) loop
               POP (L, It);
               if KIND (It) in DN_DSCRMT_DECL | DN_VARIABLE_DECL then
                  declare
                     NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, It));
                     ID : TREE;
                  begin
                     while not IS_EMPTY (NS) loop
                        POP (NS, ID);
                        if Sym_Name (ID) = Want and then Ctx.Fields.Contains (Tree_Key (ID)) then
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
            if Is_Void_Tree (CL) or else Ctx.Fields.Contains (Use_CK) then
               return;
            end if;
            Find_In_List (D (AS_DECL_S, CL));
            if not Ctx.Fields.Contains (Use_CK) then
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
                        while not IS_EMPTY (VL) and then not Ctx.Fields.Contains (Use_CK) loop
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
            if not Ctx.Fields.Contains (Use_CK) and then not Is_Void_Tree (D (SM_COMP_LIST, Base_R)) then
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
            return not Is_Void_Tree (Def) and then KIND (Def) not in DN_COMPONENT_ID | DN_DISCRIMINANT_ID;
         end;
      end if;
      return False;
   end Is_Non_Component_Object_Name;

   procedure Try_Resolve_Bitfield_Target
     (Ctx          : in out Context;
      Node         : TREE;
      Found        : out Boolean;
      Rec_Ptr      : out Unbounded_String;
      FE           : out Field_Entry;
      Comp_T       : out TREE;
      Base_Var_Def : out TREE)
   is
   begin
      Found        := False;
      Rec_Ptr      := Null_Unbounded_String;
      Comp_T       := CONST_VOID;
      Base_Var_Def := CONST_VOID;
      if Is_Void_Tree (Node) then
         return;
      end if;
      if Is_Non_Component_Object_Name (Ctx, Node) then
         declare
            OD : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Node)));
         begin
            if not Is_Void_Tree (OD) and then Ctx.Vars.Contains (Tree_Key (OD))
              and then Ctx.Vars.Element (Tree_Key (OD)).Is_Bitfield
            then
               declare
                  VO : constant Var_Info := Ctx.Vars.Element (Tree_Key (OD));
               begin
                  Found        := True;
                  Rec_Ptr      := To_Unbounded_String (Emit_Var_Addr (Ctx, VO));
                  FE           := VO.BF_FE;
                  Comp_T       := VO.Ada_Type;
                  Base_Var_Def := OD;
                  return;
               end;
            elsif not Is_Void_Tree (OD) and then not Ctx.Vars.Contains (Tree_Key (OD))
              and then KIND (OD) in DN_VARIABLE_ID | DN_CONSTANT_ID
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
                           Des_X : TREE := D (AS_DESIGNATOR, Cur_E);
                           DF_X  : TREE;
                        begin
                           while not Is_Void_Tree (Des_X) and then KIND (Des_X) = DN_SELECTED loop
                              Des_X := D (AS_DESIGNATOR, Des_X);
                           end loop;
                           DF_X := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des_X)));
                           if not Is_Void_Tree (DF_X) and then KIND (DF_X) in DN_COMPONENT_ID | DN_DISCRIMINANT_ID then
                              declare
                                 Pfx_X : constant TREE := D (AS_NAME, Cur_E);
                                 PT_X  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_X));
                                 RT_X  : constant TREE :=
                                   (if Is_Access_Type (PT_X) then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, PT_X))
                                    else PT_X);
                                 Dum_T : constant Type_Info := Get_Type_Info (Ctx, RT_X);
                                 pragma Unreferenced (Dum_T);
                                 CK_X  : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, RT_X, DF_X);
                                 CT_X  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DF_X));
                                 CTI_X : constant Type_Info := Get_Type_Info (Ctx, CT_X);
                              begin
                                 if Ctx.Fields.Contains (CK_X)
                                   and then Uses_Bitfield_Access (Ctx, Ctx.Fields.Element (CK_X), CT_X)
                                   and then CTI_X.Kind = TK_Scalar
                                 then
                                    declare
                                       GSym : constant String := "@ada_rnp__" & Qualified_Ada_Name (OD);
                                       AR   : constant String := Next_Reg (Ctx.E, "bfrpa");
                                       LP   : constant String := Next_Reg (Ctx.E, "bfrpp");
                                    begin
                                       Add_Global_Decl (Ctx.E, GSym, "extern " & GSym & " = global ptr, align 8");
                                       Emit_Inst (Ctx.E, AR & " = addr " & GSym);
                                       Emit_Inst (Ctx.E, LP & " = load.ptr " & AR & ", align 8");
                                       Found        := True;
                                       Rec_Ptr      := To_Unbounded_String (LP);
                                       FE           := Ctx.Fields.Element (CK_X);
                                       Comp_T       := CT_X;
                                       Base_Var_Def := OD;
                                       return;
                                    end;
                                 end if;
                              end;
                              exit;
                           elsif not Is_Void_Tree (DF_X)
                             and then KIND (DF_X) in DN_VARIABLE_ID | DN_CONSTANT_ID
                             and then DB (SM_RENAMES_OBJ, DF_X)
                           then
                              Cur_E := D (SM_INIT_EXP, DF_X);
                           else
                              exit;
                           end if;
                        end;
                     elsif KIND (Cur_E) in DN_USED_OBJECT_ID | DN_USED_NAME_ID then
                        declare
                           ND_X : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Cur_E)));
                        begin
                           if not Is_Void_Tree (ND_X)
                             and then KIND (ND_X) in DN_VARIABLE_ID | DN_CONSTANT_ID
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
            Des   : TREE := D (AS_DESIGNATOR, Node);
            Def_F : TREE;
         begin
            while not Is_Void_Tree (Des) and then KIND (Des) = DN_SELECTED loop
               Des := D (AS_DESIGNATOR, Des);
            end loop;
            Def_F := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
            if not Is_Void_Tree (Def_F) and then KIND (Def_F) in DN_COMPONENT_ID | DN_DISCRIMINANT_ID then
               declare
                  Pfx_E     : constant TREE := D (AS_NAME, Node);
                  Pfx_Ts    : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E));
                  Rec_Ts    : constant TREE :=
                    (if Is_Access_Type (Pfx_Ts) then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_Ts))
                     else Pfx_Ts);
                  Dummy_RTI : constant Type_Info := Get_Type_Info (Ctx, Rec_Ts);
                  pragma Unreferenced (Dummy_RTI);
                  CK        : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_Ts, Def_F);
                  CT        : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def_F));
                  CTI       : constant Type_Info := Get_Type_Info (Ctx, CT);
               begin
                  if Ctx.Fields.Contains (CK)
                    and then Uses_Bitfield_Access (Ctx, Ctx.Fields.Element (CK), CT)
                    and then CTI.Kind = TK_Scalar
                  then
                     declare
                        PLV : Expr_Val := Emit_LValue (Ctx, Pfx_E);
                        RP  : Unbounded_String;
                     begin
                        Emit_Deref_Access_Val (Ctx, PLV, Pfx_E, Unpack_Uncon_Arr => False);
                        RP := PLV.Reg;
                        if Ctx.Fields.Element (CK).In_Union and then Ctx.Enable_Checks then
                           Emit_Variant_Check_For_Field (Ctx, To_String (RP), Rec_Ts, Def_F, CK);
                        end if;
                        Found   := True;
                        Rec_Ptr := RP;
                        FE      := Ctx.Fields.Element (CK);
                        Comp_T  := CT;
                        return;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
   end Try_Resolve_Bitfield_Target;

   function Resolve_Scalar_Target
     (Ctx   : in out Context;
      Act_N : TREE) return Scalar_Target
   is
      Tgt : Scalar_Target;
      Cur : TREE := Act_N;
      BF_Found : Boolean := False;
      BF_Ptr   : Unbounded_String;
      BF_FE    : Field_Entry;
      BF_CT    : TREE;
      BF_VDef  : TREE;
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
      Try_Resolve_Bitfield_Target (Ctx, Cur, BF_Found, BF_Ptr, BF_FE, BF_CT, BF_VDef);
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
         Tgt.Is_Bit_Elem := LV.Is_Bit_Packed;
         Tgt.Bit_Idx_Reg := LV.Bit_Idx_Reg;
         Tgt.Inner_T     := LV.Ada_Type;
         Tgt.Inner_Pir   := TI.Pir_Type;
         Tgt.Inner_Al    := (if LV.Is_Bit_Packed then 1 else Natural'Max (1, LV.Align));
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
     (Ctx     : in out Context;
      Tgt     : Scalar_Target;
      Dst_T   : TREE := CONST_VOID;
      Dst_Pir : String := "") return String
   is
      Cur_R : Unbounded_String;
      Cur_P : Unbounded_String := Tgt.Inner_Pir;
      Cur_T : TREE := Tgt.Inner_T;
   begin
      if Tgt.Is_BF then
         Cur_R := To_Unbounded_String (Emit_Bitfield_Load (Ctx, To_String (Tgt.Dst_Ptr), Tgt.BF_FE, Tgt.Inner_T));
      elsif Tgt.Is_Bit_Elem then
         Cur_R := To_Unbounded_String (Emit_Bit_Load (Ctx, To_String (Tgt.Dst_Ptr), To_String (Tgt.Bit_Idx_Reg)));
      else
         declare
            R : constant String := Next_Reg (Ctx.E, "stld");
         begin
            if Tgt.Is_Shared then
               Emit_Inst (Ctx.E, R & " = load." & To_String (Tgt.Inner_Pir) & " " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Tgt.Inner_Al) & " [volatile]");
               Emit_Inst (Ctx.E, "fence [seq_cst]");
            else
               Emit_Inst (Ctx.E, R & " = load." & To_String (Tgt.Inner_Pir) & " " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Tgt.Inner_Al));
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
            Fin_R : constant String :=
              Emit_Typed_Scalar_Convert (Ctx, To_String (Cur_R), Cur_T, To_String (Cur_P), Dst_T, Dst_Pir, Check_Range => True);
         begin
            Emit_Discriminant_Check (Ctx, Fin_R, Dst_T, Is_Access => True);
            return Fin_R;
         end;
      end if;
      return To_String (Cur_R);
   end Emit_Load_Scalar_Target;

   procedure Emit_Store_Scalar_Target
     (Ctx     : in out Context;
      Tgt     : Scalar_Target;
      Val_Reg : String;
      Val_Pir : String;
      Val_T   : TREE)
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
         Ov    : Var_Saved_Overlay;
         DScp  : Temp_Var_Scope;
         Fin_R : Unbounded_String;
      begin
         Push_Var_Saved_Overlay (Ctx, Tgt.Obj_Node, Tgt.Inner_T, Ov);
         if Length (Tgt.Rec_Ptr) > 0 and then not Is_Void_Tree (Tgt.Rec_Type) then
            Bind_Record_Discs_For_Component (Ctx, To_String (Tgt.Rec_Ptr), Tgt.Rec_Type, DScp);
         end if;
         Fin_R := To_Unbounded_String
           (Emit_Typed_Scalar_Convert (Ctx, To_String (Cur_R), Cur_T, To_String (Cur_P), Tgt.Inner_T, To_String (Tgt.Inner_Pir), Check_Range => True));
         Emit_Discriminant_Check (Ctx, To_String (Fin_R), Tgt.Inner_T, Is_Access => True);
         Restore_Temp_Vars (Ctx, DScp);
         Pop_Var_Saved_Overlay (Ctx, Ov);
         if Tgt.Is_BF then
            Emit_Bitfield_Store (Ctx, To_String (Tgt.Dst_Ptr), Tgt.BF_FE, To_String (Fin_R), To_String (Tgt.Inner_Pir), Tgt.Inner_T);
         elsif Tgt.Is_Bit_Elem then
            Emit_Bit_Store (Ctx, To_String (Tgt.Dst_Ptr), To_String (Tgt.Bit_Idx_Reg), To_String (Fin_R));
         else
            declare
               Enc_R : constant String := Emit_Mem_Encode_Scalar (Ctx, To_String (Fin_R), To_String (Tgt.Inner_Pir), Tgt.Inner_T);
            begin
               if Tgt.Is_Shared then
                  Emit_Inst (Ctx.E, "fence [seq_cst]");
                  Emit_Inst (Ctx.E, "store." & To_String (Tgt.Inner_Pir) & " " & Enc_R & ", " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Tgt.Inner_Al) & " [volatile]");
                  Emit_Inst (Ctx.E, "fence [seq_cst]");
               else
                  Emit_Inst (Ctx.E, "store." & To_String (Tgt.Inner_Pir) & " " & Enc_R & ", " & To_String (Tgt.Dst_Ptr) & ", align " & Img (Tgt.Inner_Al));
               end if;
            end;
         end if;
      end;
   end Emit_Store_Scalar_Target;

   function Emit_Mem_Encode_Scalar
     (Ctx     : in out Context;
      Val_Reg : String;
      Val_Pir : String;
      Ada_T   : TREE) return String
   is
      BT : constant TREE := Find_Enum_Rep_Type (Ctx, Ada_T);
   begin
      if Is_Void_Tree (BT) then
         return Val_Reg;
      end if;
      declare
         Rep64 : constant String := Emit_Enum_Pos_To_Rep_I64 (Ctx, BT, Val_Reg, Val_Pir);
      begin
         return Emit_Int_Convert (Ctx, Rep64, "i64", Val_Pir);
      end;
   end Emit_Mem_Encode_Scalar;

   function Emit_Mem_Decode_Scalar
     (Ctx     : in out Context;
      Raw_Reg : String;
      Raw_Pir : String;
      Ada_T   : TREE) return String
   is
      BT : constant TREE := Find_Enum_Rep_Type (Ctx, Ada_T);
   begin
      if Is_Void_Tree (BT) then
         return Raw_Reg;
      end if;
      declare
         R64 : constant String := Emit_Int_Convert (Ctx, Raw_Reg, Raw_Pir, "i64",
           Is_Unsigned => not Enum_Rep_Has_Negative (BT));
         P64 : constant String := Emit_Enum_Rep_I64_To_Pos (Ctx, BT, R64);
      begin
         return Emit_Int_Convert (Ctx, P64, "i64", Raw_Pir);
      end;
   end Emit_Mem_Decode_Scalar;

   function Emit_Create_Task_Handle
     (Ctx          : in out Context;
      Task_Spec    : TREE;
      Activate_Now : Boolean := False) return String
   is
      TS : constant TREE := Subst_Resolve_Type (Ctx, Task_Spec);
      TK : constant Unsigned_32 := Tree_Key (TS);
      TI : Task_Info;
      M_Reg  : Unbounded_String := Ctx.Cur_Master_Reg;
      Fn_Ptr : constant String := Next_Reg (Ctx.E, "tfn");
      Env_R  : Unbounded_String := To_Unbounded_String ("0");
      TH_Reg : Unbounded_String;
   begin
      Register_Task_Spec (Ctx, TS, Ctx.Cur_Subp_Key);
      if not Ctx.Tasks.Contains (TK) then
         declare
            Z : constant String := Next_Reg (Ctx.E, "t0");
         begin
            Emit_Inst (Ctx.E, Z & " = const.ptr 0");
            return Z;
         end;
      end if;
      TI := Ctx.Tasks.Element (TK);
      if Length (M_Reg) = 0 then
         Emit_Call_Or_Invoke (Ctx, "@__ada_global_master", "", "ptr", M_Reg, Nounwind => True);
      end if;
      if TI.Parent_Subp /= 0 then
         Env_R := To_Unbounded_String (Emit_Parent_Frame_Ptr (Ctx, TI.Parent_Subp));
      end if;
      Add_Extern_Func (Ctx.E, To_String (TI.Body_Fn),
        "extern func " & To_String (TI.Body_Fn) & "(%__sl: ptr, %__self: ptr) -> void cc ""c""");
      Emit_Inst (Ctx.E, Fn_Ptr & " = addr " & To_String (TI.Body_Fn));
      declare
         NE_Arg : Unbounded_String := To_Unbounded_String (Img (TI.Num_Entries));

         function Emit_Elab_Flag_Addr return String is
         begin
            if TI.Elab_Is_Local then
               if TI.Elab_Owner = Ctx.Cur_Subp_Key then
                  return To_String (TI.Elab_Flag);
               elsif TI.Elab_Cap_Slot > 0 then
                  declare
                     SP : constant String := Emit_Captured_Slot_Ptr (Ctx, TI.Elab_Owner, Integer (TI.Elab_Cap_Slot));
                  begin
                     if SP /= "0" then
                        declare
                           LP : constant String := Next_Reg (Ctx.E, "tfl");
                        begin
                           Emit_Inst (Ctx.E, LP & " = load.ptr " & SP & ", align 8");
                           return LP;
                        end;
                     end if;
                  end;
               end if;
               if Length (TI.Elab_Fallback) > 0 then
                  declare
                     FA : constant String := Next_Reg (Ctx.E, "tfa");
                  begin
                     Emit_Inst (Ctx.E, FA & " = addr " & To_String (TI.Elab_Fallback));
                     return FA;
                  end;
               end if;
               return "";
            else
               declare
                  FSym : constant String := To_String (TI.Elab_Flag);
                  FA   : constant String := Next_Reg (Ctx.E, "tfa");
                  SK   : constant String := (if TI.Elab_Is_Tls then "tls " else "global ");
               begin
                  Add_Global_Decl (Ctx.E, FSym, "extern " & FSym & " = " & SK & "i8, align 1");
                  Emit_Inst (Ctx.E, FA & " = addr " & FSym);
                  return FA;
               end;
            end if;
         end Emit_Elab_Flag_Addr;
      begin
         if TI.Has_Dyn_Entries then
            declare
               Loc_DP : Unbounded_String;
            begin
               if TI.Dyn_Is_Local then
                  if TI.Dyn_Owner = Ctx.Cur_Subp_Key and then Length (TI.Dyn_Local_Reg) > 0 then
                     Loc_DP := TI.Dyn_Local_Reg;
                  elsif TI.Dyn_Cap_Slot > 0 then
                     declare
                        SP : constant String := Emit_Captured_Slot_Ptr (Ctx, TI.Dyn_Owner, Integer (TI.Dyn_Cap_Slot));
                     begin
                        if SP /= "0" then
                           declare
                              LP : constant String := Next_Reg (Ctx.E, "tnel");
                           begin
                              Emit_Inst (Ctx.E, LP & " = load.ptr " & SP & ", align 8");
                              Loc_DP := To_Unbounded_String (LP);
                           end;
                        end if;
                     end;
                  end if;
               end if;
               if Length (Loc_DP) > 0 then
                  declare
                     DV : constant String := Next_Reg (Ctx.E, "tnev");
                  begin
                     Emit_Inst (Ctx.E, DV & " = load.i32 " & To_String (Loc_DP) & ", align 4");
                     NE_Arg := To_Unbounded_String (DV);
                  end;
               elsif Length (TI.Dyn_Entries_Sym) > 0 then
                  declare
                     DSym : constant String := To_String (TI.Dyn_Entries_Sym);
                     DA   : constant String := Next_Reg (Ctx.E, "tnea");
                     DV   : constant String := Next_Reg (Ctx.E, "tnev");
                  begin
                     if TI.Dyn_Entries_Exp then
                        Add_Global_Decl (Ctx.E, DSym, "extern " & DSym & " = global i32, align 4");
                     else
                        Add_Global_Decl (Ctx.E, DSym, DSym & " = global i32 = " & Img (TI.Num_Entries) & ", align 4");
                     end if;
                     Emit_Inst (Ctx.E, DA & " = addr " & DSym);
                     Emit_Inst (Ctx.E, DV & " = load.i32 " & DA & ", align 4");
                     NE_Arg := To_Unbounded_String (DV);
                  end;
               end if;
            end;
         end if;
      declare
         Has_Dyn_SS : constant Boolean :=
           not Is_Void_Tree (TI.Storage_Size_Exp)
           and then Ctx.Saved_Expr_Vals.Contains (Tree_Key (TI.Storage_Size_Exp))
           and then (Ctx.Saved_Expr_Vals.Element (Tree_Key (TI.Storage_Size_Exp)).Is_Global
                     or else Ctx.Saved_Expr_Vals.Element (Tree_Key (TI.Storage_Size_Exp)).Owner_Subp = Ctx.Cur_Subp_Key
                     or else Ctx.Saved_Expr_Vals.Element (Tree_Key (TI.Storage_Size_Exp)).Cap_Slot > 0);
         procedure Emit_Set_Task_SS (TH : String) is
            Dummy_S : Unbounded_String;
         begin
            if TI.Storage_Size > 0 then
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_stack_size",
                 TH & ", " & Img (Long_Long_Integer (TI.Storage_Size)), "", Dummy_S, Nounwind => True);
            elsif Has_Dyn_SS then
               declare
                  SE_V : Expr_Val;
                  S64  : Unbounded_String;
               begin
                  if Try_Load_Saved_Expr (Ctx, TI.Storage_Size_Exp, SE_V) then
                     S64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (SE_V.Reg), To_String (SE_V.Pir_Type), SE_V.Ada_Type));
                     Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_stack_size",
                       TH & ", " & To_String (S64), "", Dummy_S, Nounwind => True);
                  end if;
               end;
            end if;
         end Emit_Set_Task_SS;
      begin
      if Activate_Now then
         if Ctx.Enable_Checks and then Length (TI.Elab_Flag) > 0 then
            declare
               FA : constant String := Emit_Elab_Flag_Addr;
            begin
               if FA'Length > 0 then
                  declare
                     FV : constant String := Next_Reg (Ctx.E, "tfv");
                     NE : constant String := Next_Reg (Ctx.E, "tne");
                  begin
                     Emit_Inst (Ctx.E, FV & " = load.i8 " & FA & ", align 1");
                     Emit_Inst (Ctx.E, NE & " = cmp_eq.i8 " & FV & ", 0");
                     Emit_Check_Fail_If (Ctx, NE, Program_Error_Tag (Ctx));
                  end;
               end if;
            end;
         end if;
         if TI.Has_Priority or else TI.Storage_Size > 0 or else Has_Dyn_SS then
            declare
               Mk    : Unbounded_String;
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_master_mark", To_String (M_Reg), "ptr", Mk);
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_create",
                 To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_R) & ", " & To_String (NE_Arg),
                 "ptr", TH_Reg);
               if TI.Has_Priority then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_priority",
                    To_String (TH_Reg) & ", " & Img (TI.Priority), "", Dummy, Nounwind => True);
               end if;
               Emit_Set_Task_SS (To_String (TH_Reg));
               Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate_since",
                 To_String (M_Reg) & ", " & To_String (Mk), "", Dummy);
            end;
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_task_create_and_activate",
              To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_R) & ", " & To_String (NE_Arg),
              "ptr", TH_Reg);
         end if;
      else
         Emit_Call_Or_Invoke (Ctx, "@__ada_task_create",
           To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_R) & ", " & To_String (NE_Arg),
           "ptr", TH_Reg);
         if TI.Has_Priority then
            declare
               Dummy_P : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_priority",
                 To_String (TH_Reg) & ", " & Img (TI.Priority), "", Dummy_P, Nounwind => True);
            end;
         end if;
         Emit_Set_Task_SS (To_String (TH_Reg));
         if Ctx.Cur_Task_Group_Id /= 0 then
            declare
               Dummy_G : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_group",
                 To_String (TH_Reg) & ", " & Img (Long_Long_Integer (Ctx.Cur_Task_Group_Id)), "", Dummy_G, Nounwind => True);
            end;
         end if;
         if Ctx.Enable_Checks and then Length (TI.Elab_Flag) > 0 then
            declare
               FA    : constant String := Emit_Elab_Flag_Addr;
               Dummy : Unbounded_String;
            begin
               if FA'Length > 0 then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_elab_flag",
                    To_String (TH_Reg) & ", " & FA, "", Dummy, Nounwind => True);
               end if;
            end;
         end if;
      end if;
      end;
      end;
      return To_String (TH_Reg);
   end Emit_Create_Task_Handle;

   function Emit_Entry_Index_Reg
     (Ctx     : in out Context;
      EI      : Entry_Info;
      Fam_Exp : TREE) return String
   is
      Base_R    : Unbounded_String;
      Loc_Fam_P : Unbounded_String;
   begin
      if EI.Fam_Is_Local then
         if EI.Fam_Owner = Ctx.Cur_Subp_Key and then Length (EI.Fam_Local_Reg) > 0 then
            Loc_Fam_P := EI.Fam_Local_Reg;
         elsif EI.Fam_Cap_Slot > 0 then
            declare
               SP : constant String := Emit_Captured_Slot_Ptr (Ctx, EI.Fam_Owner, Integer (EI.Fam_Cap_Slot));
            begin
               if SP /= "0" then
                  declare
                     LP : constant String := Next_Reg (Ctx.E, "eflp");
                  begin
                     Emit_Inst (Ctx.E, LP & " = load.ptr " & SP & ", align 8");
                     Loc_Fam_P := To_Unbounded_String (LP);
                  end;
               end if;
            end;
         end if;
      end if;

      if Length (Loc_Fam_P) > 0 then
         declare
            BP : constant String := Next_Reg (Ctx.E, "eflbp");
            BV : constant String := Next_Reg (Ctx.E, "efbv");
         begin
            Add_Type_Decl (Ctx.E, "type @__ada_ef_loc = { i64, i64, i32 }");
            Emit_Inst (Ctx.E, BP & " = field_ptr @__ada_ef_loc, " & To_String (Loc_Fam_P) & ", 2");
            Emit_Inst (Ctx.E, BV & " = load.i32 " & BP & ", align 4");
            Base_R := To_Unbounded_String (BV);
         end;
      elsif Length (EI.Fam_Base_Sym) > 0 then
         declare
            BSym : constant String := To_String (EI.Fam_Base_Sym);
            BA   : constant String := Next_Reg (Ctx.E, "efba");
            BV   : constant String := Next_Reg (Ctx.E, "efbv");
         begin
            if EI.Fam_Exported then
               Add_Global_Decl (Ctx.E, BSym, "extern " & BSym & " = global i32, align 4");
            else
               Add_Global_Decl (Ctx.E, BSym, BSym & " = global i32 = " & Img (EI.Base_Idx) & ", align 4");
            end if;
            Emit_Inst (Ctx.E, BA & " = addr " & BSym);
            Emit_Inst (Ctx.E, BV & " = load.i32 " & BA & ", align 4");
            Base_R := To_Unbounded_String (BV);
         end;
      else
         declare
            C : constant String := Next_Reg (Ctx.E, "efi");
         begin
            Emit_Inst (Ctx.E, C & " = const.i32 " & Img (EI.Base_Idx));
            Base_R := To_Unbounded_String (C);
         end;
      end if;

      if EI.Is_Family and then not Is_Void_Tree (Fam_Exp) then
         declare
            IV  : constant Expr_Val := Emit_Expr (Ctx, Fam_Exp);
            I64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), IV.Ada_Type);
            D64 : constant String := Next_Reg (Ctx.E, "efd64");
            D1  : Unbounded_String;
            A1  : constant String := Next_Reg (Ctx.E, "efa");
         begin
            if EI.Fam_Is_Static then
               if Ctx.Enable_Checks then
                  declare
                     LoC : constant String := Next_Reg (Ctx.E, "eflo");
                     HiC : constant String := Next_Reg (Ctx.E, "efhi");
                     Bad : constant String := Next_Reg (Ctx.E, "efb");
                  begin
                     Emit_Inst (Ctx.E, LoC & " = cmp_lt_s.i64 " & I64 & ", " & Img (Long_Long_Integer (EI.Fam_Lo)));
                     Emit_Inst (Ctx.E, HiC & " = cmp_gt_s.i64 " & I64 & ", " & Img (Long_Long_Integer (EI.Fam_Hi)));
                     Emit_Inst (Ctx.E, Bad & " = or.i8 " & LoC & ", " & HiC);
                     Emit_Check_Fail_If (Ctx, Bad);
                  end;
               end if;
               Emit_Inst (Ctx.E, D64 & " = sub.i64 " & I64 & ", " & Img (Long_Long_Integer (EI.Fam_Lo)));
            else
               declare
                  Lo64, Hi64 : Unbounded_String;
               begin
                  if Length (Loc_Fam_P) > 0 then
                     declare
                        LP : constant String := Next_Reg (Ctx.E, "efllp");
                        LV : constant String := Next_Reg (Ctx.E, "eflv");
                        HP : constant String := Next_Reg (Ctx.E, "eflhp");
                        HV : constant String := Next_Reg (Ctx.E, "efhv");
                     begin
                        Emit_Inst (Ctx.E, LP & " = field_ptr @__ada_ef_loc, " & To_String (Loc_Fam_P) & ", 0");
                        Emit_Inst (Ctx.E, LV & " = load.i64 " & LP & ", align 8");
                        Emit_Inst (Ctx.E, HP & " = field_ptr @__ada_ef_loc, " & To_String (Loc_Fam_P) & ", 1");
                        Emit_Inst (Ctx.E, HV & " = load.i64 " & HP & ", align 8");
                        Lo64 := To_Unbounded_String (LV);
                        Hi64 := To_Unbounded_String (HV);
                     end;
                  elsif Length (EI.Fam_Lo_Sym) > 0 and then Length (EI.Fam_Hi_Sym) > 0 then
                     declare
                        LSym : constant String := To_String (EI.Fam_Lo_Sym);
                        HSym : constant String := To_String (EI.Fam_Hi_Sym);
                        LA   : constant String := Next_Reg (Ctx.E, "efla");
                        LV   : constant String := Next_Reg (Ctx.E, "eflv");
                        HA   : constant String := Next_Reg (Ctx.E, "efha");
                        HV   : constant String := Next_Reg (Ctx.E, "efhv");
                     begin
                        if EI.Fam_Exported then
                           Add_Global_Decl (Ctx.E, LSym, "extern " & LSym & " = global i64, align 8");
                           Add_Global_Decl (Ctx.E, HSym, "extern " & HSym & " = global i64, align 8");
                        else
                           Add_Global_Decl (Ctx.E, LSym, LSym & " = global i64 = 0, align 8");
                           Add_Global_Decl (Ctx.E, HSym, HSym & " = global i64 = -1, align 8");
                        end if;
                        Emit_Inst (Ctx.E, LA & " = addr " & LSym);
                        Emit_Inst (Ctx.E, LV & " = load.i64 " & LA & ", align 8");
                        Emit_Inst (Ctx.E, HA & " = addr " & HSym);
                        Emit_Inst (Ctx.E, HV & " = load.i64 " & HA & ", align 8");
                        Lo64 := To_Unbounded_String (LV);
                        Hi64 := To_Unbounded_String (HV);
                     end;
                  else
                     declare
                        RT2, LoR, HiR : Unbounded_String;
                        Fam_T : constant TREE :=
                          (if not Is_Void_Tree (EI.Fam_DR) and then KIND (EI.Fam_DR) = DN_RANGE
                             and then not Is_Void_Tree (D (AS_EXP1, EI.Fam_DR))
                             and then KIND (D (AS_EXP1, EI.Fam_DR)) in CLASS_EXP
                           then Subst_Tree (Ctx, D (SM_EXP_TYPE, D (AS_EXP1, EI.Fam_DR)))
                           else IV.Ada_Type);
                     begin
                        Emit_Discrete_Range (Ctx, EI.Fam_DR, RT2, LoR, HiR);
                        Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LoR), To_String (RT2), Fam_T));
                        Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (HiR), To_String (RT2), Fam_T));
                     end;
                  end if;
                  if Ctx.Enable_Checks then
                     declare
                        LoC : constant String := Next_Reg (Ctx.E, "eflo");
                        HiC : constant String := Next_Reg (Ctx.E, "efhi");
                        Bad : constant String := Next_Reg (Ctx.E, "efb");
                     begin
                        Emit_Inst (Ctx.E, LoC & " = cmp_lt_s.i64 " & I64 & ", " & To_String (Lo64));
                        Emit_Inst (Ctx.E, HiC & " = cmp_gt_s.i64 " & I64 & ", " & To_String (Hi64));
                        Emit_Inst (Ctx.E, Bad & " = or.i8 " & LoC & ", " & HiC);
                        Emit_Check_Fail_If (Ctx, Bad);
                     end;
                  end if;
                  Emit_Inst (Ctx.E, D64 & " = sub.i64 " & I64 & ", " & To_String (Lo64));
               end;
            end if;
            D1 := To_Unbounded_String (Emit_Int_Convert (Ctx, D64, "i64", "i32"));
            Emit_Inst (Ctx.E, A1 & " = add.i32 " & To_String (D1) & ", " & To_String (Base_R));
            return A1;
         end;
      else
         return To_String (Base_R);
      end if;
   end Emit_Entry_Index_Reg;

   function Emit_Duration_Ns
     (Ctx     : in out Context;
      Dur_Exp : TREE) return String
   is
      V   : constant Expr_Val := Emit_Expr (Ctx, Dur_Exp);
      PT  : constant String := To_String (V.Pir_Type);
      F64 : Unbounded_String;
      Sc  : constant String := Next_Reg (Ctx.E, "dns");
      Ns  : constant String := Next_Reg (Ctx.E, "dni");
   begin
      if PT = "f32" or else PT = "f64" then
         declare
            Chk : constant String := (if Ctx.Enable_Checks then "1" else "0");
            NsU : Unbounded_String;
         begin
            F64 := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (V.Reg), PT, "f64"));
            Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & To_String (F64) & ", 1.0E+9");
            Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
              Sc & ", -1152921504606846975, 1152921504606846975, " & Chk, "i64", NsU);
            return To_String (NsU);
         end;
      elsif Is_Fixed_Type (Subst_Resolve_Type (Ctx, V.Ada_Type)) then
         declare
            Fl : constant String := Next_Reg (Ctx.E, "dfl");
            Sm : constant IEEE_Float_64 := Fixed_Small (Subst_Resolve_Type (Ctx, V.Ada_Type)) * 1.0E9;
         begin
            Emit_Inst (Ctx.E, Fl & " = sitofp.f64 " & To_String (V.Reg));
            Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & Fl & ", " & Format_Float64 (Sm));
            Emit_Inst (Ctx.E, Ns & " = fptosi.i64 " & Sc & " [sat]");
            return Ns;
         end;
      else
         return Emit_Int_Convert (Ctx, To_String (V.Reg), PT, "i64");
      end if;
   end Emit_Duration_Ns;

   function Emit_Discrete_Attr_Op
     (Ctx      : in out Context;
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
            V      : constant Expr_Val := Emit_Expr (Ctx, Arg_N);
            V64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
            Out_PT : constant String := To_String (TI.Pir_Type);
            Out_R  : Unbounded_String;
         begin
            if Ctx.Enable_Checks and then Int_Bits_Of_Pir (Out_PT) < 64 then
               if not Is_Void_Tree (Res_Type) and then Is_Discrete_Type (Subst_Resolve_Type (Ctx, Res_Type)) then
                  Emit_Range_Check (Ctx, V64, "i64", Res_Type);
               else
                  declare
                     LoC : constant String := Next_Reg (Ctx.E, "plo");
                     HiC : constant String := Next_Reg (Ctx.E, "phi");
                     Bad : constant String := Next_Reg (Ctx.E, "pbd");
                     MinB, MaxB : Long_Long_Integer;
                  begin
                     Get_Pir_Int_Bounds (Out_PT, Is_Unsigned_Scalar (Res_Type, Out_PT), MinB, MaxB);
                     Emit_Inst (Ctx.E, LoC & " = cmp_lt_s.i64 " & V64 & ", " & Img (MinB));
                     Emit_Inst (Ctx.E, HiC & " = cmp_gt_s.i64 " & V64 & ", " & Img (MaxB));
                     Emit_Inst (Ctx.E, Bad & " = or.i8 " & LoC & ", " & HiC);
                     Emit_Check_Fail_If (Ctx, Bad);
                  end;
               end if;
            end if;
            Out_R := To_Unbounded_String (Emit_Int_Convert (Ctx, V64, "i64", Out_PT));
            Res.Kind := EK_Scalar; Res.Ada_Type := Res_Type; Res.Pir_Type := TI.Pir_Type; Res.Align := TI.Align;
            Res.Reg  := Out_R;
            return Res;
         end;

      elsif AName = "VAL" then
         declare
            Base_T : constant TREE :=
              (if not Is_Void_Tree (Pfx_T) then Subst_Base_Type (Ctx, Pfx_T) else Subst_Base_Type (Ctx, Res_Type));
            BTI    : constant Type_Info := Get_Type_Info (Ctx, Base_T);
            Out_PT : constant String := To_String (BTI.Pir_Type);
            V      : constant Expr_Val := Emit_Expr (Ctx, Arg_N);
            I64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
            Cv     : Unbounded_String;
         begin
            -- LRM 3.5.5(6) & 8.5(7): check in i64 against T'Base BEFORE narrowing; result subtype is T'Base!
            Emit_Range_Check (Ctx, I64, "i64", Base_T);
            Cv := To_Unbounded_String (Emit_Int_Convert (Ctx, I64, "i64", Out_PT));
            Res.Kind := EK_Scalar; Res.Ada_Type := Base_T; Res.Pir_Type := BTI.Pir_Type; Res.Align := BTI.Align;
            Res.Reg  := Cv;
            return Res;
         end;

      elsif AName = "SUCC" or else AName = "PRED" then
         declare
            Base_T : constant TREE :=
              (if not Is_Void_Tree (Pfx_T) then Subst_Base_Type (Ctx, Pfx_T) else Subst_Base_Type (Ctx, Res_Type));
            BTI    : constant Type_Info := Get_Type_Info (Ctx, Base_T);
            Out_PT : constant String := To_String (BTI.Pir_Type);
            V      : constant Expr_Val := Emit_Expr (Ctx, Arg_N, Base_T);
            V64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
            R64    : constant String := Next_Reg (Ctx.E, "sp64");
            Op     : constant String := (if AName = "SUCC" then "add" else "sub");
            OutR   : Unbounded_String;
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
            OutR := To_Unbounded_String (Emit_Int_Convert (Ctx, R64, "i64", Out_PT));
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
                  Emit_Inst (Ctx.E, SP & " = load.ptr " & PE & ", align 8");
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
         PT : constant String := (if To_String (TI.Pir_Type) = "void" then "i32" else To_String (TI.Pir_Type));
      begin
         Emit_Inst (Ctx.E, R & " = const." & PT & " 0");
         Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
         Res.Pir_Type := To_Unbounded_String (PT); Res.Ada_Type := Res_Type; Res.Align := TI.Align;
         return Res;
      end;
   end Emit_Discrete_Attr_Op;

   procedure Ensure_Enum_Tables_Pkg
     (Ctx       : in out Context;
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
               Add_Data_Decl (Ctx.E, PS, PS & " = data align 8 { 0, 0, 0, 0, 0, 0, 0, 0 }");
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
         PBuf : Unbounded_String := To_Unbounded_String (PS & " = data align 8 { ");
      begin
         Ptrs_Sym := To_Unbounded_String (PS);
         Count := 0;
         while not IS_EMPTY (Lits) loop
            POP (Lits, Lit);
            declare
               Raw_Txt : constant String := Sym_Name (Lit);
               Txt : constant String :=
                 (if Is_Character_Type (BE) and then Raw_Txt'Length >= 2 and then Raw_Txt (Raw_Txt'First) = '_'
                  then Raw_Txt (Raw_Txt'First + 1 .. Raw_Txt'Last)
                  else Raw_Txt);
               SS  : constant String := "@__ada_es_" & Key & "_" & Img (Idx);
            begin
               if not Has_Symbol (Ctx.E, PS) then
                  Add_Data_Decl (Ctx.E, SS,
                    SS & " = data align 1 { """ & Escape_Pir_String (Txt) & "\0"" }");
                  if Idx > 0 then
                     Append (PBuf, ", ");
                  end if;
                  Append (PBuf, "ptr " & SS);
               end if;
               Idx := Idx + 1;
            end;
         end loop;
         Count := Idx;
         if not Has_Symbol (Ctx.E, PS) then
            if Idx = 0 then
               Append (PBuf, "0, 0, 0, 0, 0, 0, 0, 0");
            end if;
            Append (PBuf, " }");
            Add_Data_Decl (Ctx.E, PS, To_String (PBuf));
         end if;
      end;
   end Ensure_Enum_Tables_Pkg;


   -- Forwarding wrappers to domain child packages (Cg_Expr.Composite, Cg_Expr.Call)
   function Needs_Record_Rep_Conv
     (Ctx   : in out Context;
      Src_T : TREE;
      Dst_T : TREE) return Boolean
   is
      Src_BR : constant TREE := Subst_Base_Type (Ctx, Src_T);
      Dst_BR : constant TREE := Subst_Base_Type (Ctx, Dst_T);
   begin
      if Is_Void_Tree (Src_BR) or else Is_Void_Tree (Dst_BR)
        or else KIND (Src_BR) /= DN_RECORD or else KIND (Dst_BR) /= DN_RECORD
        or else Src_BR = Dst_BR
      then
         return False;
      end if;
      return not Is_Void_Tree (D (SM_REPRESENTATION, Src_BR))
        or else not Is_Void_Tree (D (SM_REPRESENTATION, Dst_BR))
        or else Get_Type_Info (Ctx, Src_BR).Byte_Size /= Get_Type_Info (Ctx, Dst_BR).Byte_Size;
   end Needs_Record_Rep_Conv;

   procedure Emit_Copy_Composite
     (Ctx         : in out Context;
      Dst_Ptr     : String;
      Src         : Expr_Val;
      Dst_Type    : TREE;
      Max_Align   : Natural := 8;
      Dst_Bit_Off : String := "")
   is
   begin
      Cg_Expr.Composite.Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align, Dst_Bit_Off);
   end Emit_Copy_Composite;

   procedure Emit_Init_Composite
     (Ctx          : in out Context;
      Dst_Ptr      : String;
      Dst_Type     : TREE;
      Init_Node    : TREE;
      Dst_Firsts   : Str_Array_4 := (others => Null_Unbounded_String);
      Dst_Lasts    : Str_Array_4 := (others => Null_Unbounded_String);
      Exact_Bounds : Boolean := False;
      Max_Align    : Natural := 8)
   is
   begin
      Cg_Expr.Composite.Emit_Init_Composite (Ctx, Dst_Ptr, Dst_Type, Init_Node, Dst_Firsts, Dst_Lasts, Exact_Bounds, Max_Align);
   end Emit_Init_Composite;

   procedure Emit_Default_Init
     (Ctx            : in out Context;
      Dst_Ptr        : String;
      Dst_Type       : TREE;
      Activate_Tasks : Boolean := False;
      Max_Align      : Natural := 8)
   is
   begin
      Cg_Expr.Composite.Emit_Default_Init (Ctx, Dst_Ptr, Dst_Type, Activate_Tasks, Max_Align);
   end Emit_Default_Init;

   function Find_Enum_Rep_Type (Ctx : Context; T : TREE) return TREE is
   begin
      return Cg_Expr.Composite.Find_Enum_Rep_Type (Ctx, T);
   end Find_Enum_Rep_Type;

   function Enum_Rep_Has_Negative (BT : TREE) return Boolean is
   begin
      return Cg_Expr.Composite.Enum_Rep_Has_Negative (BT);
   end Enum_Rep_Has_Negative;

   function Emit_Enum_Rep_Table (Ctx : in out Context; BT : TREE; Count : out Natural) return String is
   begin
      return Cg_Expr.Composite.Emit_Enum_Rep_Table (Ctx, BT, Count);
   end Emit_Enum_Rep_Table;

   function Emit_Enum_Pos_To_Rep_I64
     (Ctx    : in out Context;
      BT     : TREE;
      Val_R  : String;
      Pir_Ty : String) return String
   is
   begin
      return Cg_Expr.Composite.Emit_Enum_Pos_To_Rep_I64 (Ctx, BT, Val_R, Pir_Ty);
   end Emit_Enum_Pos_To_Rep_I64;

   function Emit_Enum_Rep_I64_To_Pos
     (Ctx     : in out Context;
      BT      : TREE;
      Rep_I64 : String) return String
   is
   begin
      return Cg_Expr.Composite.Emit_Enum_Rep_I64_To_Pos (Ctx, BT, Rep_I64);
   end Emit_Enum_Rep_I64_To_Pos;

   procedure Emit_Variant_Check_For_Field
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_T     : TREE;
      Field_Def : TREE;
      Use_CK    : Unsigned_32)
   is
   begin
      Cg_Expr.Composite.Emit_Variant_Check_For_Field (Ctx, Rec_Ptr, Rec_T, Field_Def, Use_CK);
   end Emit_Variant_Check_For_Field;

   function Emit_Bitfield_Load
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      FE        : Field_Entry;
      Comp_Type : TREE) return String
   is
   begin
      return Cg_Expr.Composite.Emit_Bitfield_Load (Ctx, Rec_Ptr, FE, Comp_Type);
   end Emit_Bitfield_Load;

   procedure Emit_Bitfield_Store
     (Ctx          : in out Context;
      Rec_Ptr      : String;
      FE           : Field_Entry;
      Val_Reg      : String;
      Val_Pir_Type : String;
      Comp_Type    : TREE)
   is
   begin
      Cg_Expr.Composite.Emit_Bitfield_Store (Ctx, Rec_Ptr, FE, Val_Reg, Val_Pir_Type, Comp_Type);
   end Emit_Bitfield_Store;

   function Emit_Field_Addr
     (Ctx     : in out Context;
      Rec_Ptr : String;
      Rec_Pir : String;
      FE      : Field_Entry;
      Prefix  : String := "fp") return String
   is
   begin
      return Cg_Expr.Composite.Emit_Field_Addr (Ctx, Rec_Ptr, Rec_Pir, FE, Prefix);
   end Emit_Field_Addr;

   function Emit_Load_Field_Scalar
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Prefix    : String := "fv";
      Max_Align : Natural := 8) return String
   is
   begin
      return Cg_Expr.Composite.Emit_Load_Field_Scalar (Ctx, Rec_Ptr, Rec_Pir, FE, Comp_Type, Comp_TI, Prefix, Max_Align);
   end Emit_Load_Field_Scalar;

   procedure Emit_Store_Field_Scalar
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Val_Reg   : String;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Max_Align : Natural := 8)
   is
   begin
      Cg_Expr.Composite.Emit_Store_Field_Scalar (Ctx, Rec_Ptr, Rec_Pir, FE, Val_Reg, Comp_Type, Comp_TI, Max_Align);
   end Emit_Store_Field_Scalar;

   function Emit_Load_Field_I64
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_Pir   : String;
      FE        : Field_Entry;
      Comp_Type : TREE;
      Comp_TI   : Type_Info;
      Max_Align : Natural := 8) return String
   is
   begin
      return Cg_Expr.Composite.Emit_Load_Field_I64 (Ctx, Rec_Ptr, Rec_Pir, FE, Comp_Type, Comp_TI, Max_Align);
   end Emit_Load_Field_I64;

   function Type_Has_Dyn_Arr
     (Ctx   : in out Context;
      T     : TREE;
      Depth : Natural := 0) return Boolean
   is
   begin
      return Cg_Expr.Composite.Type_Has_Dyn_Arr (Ctx, T, Depth);
   end Type_Has_Dyn_Arr;

   procedure Emit_Deep_Copy_Elem_At
     (Ctx       : in out Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Max_Align : Natural := 8)
   is
   begin
      Cg_Expr.Composite.Emit_Deep_Copy_Elem_At (Ctx, Elem_Ptr, Elem_Type, Max_Align);
   end Emit_Deep_Copy_Elem_At;

   function Emit_Variant_Choice_Match
     (Ctx       : in out Context;
      DV64      : String;
      Disc_Type : TREE;
      Choice_S  : TREE;
      Is_Others : out Boolean) return String
   is
   begin
      return Cg_Expr.Composite.Emit_Variant_Choice_Match (Ctx, DV64, Disc_Type, Choice_S, Is_Others);
   end Emit_Variant_Choice_Match;

   procedure Emit_Record_Rep_Copy_Into
     (Ctx        : in out Context;
      Dst_Ptr    : String;
      Dst_T      : TREE;
      Src_Ptr    : String;
      Src_T      : TREE;
      Discs_Only : Boolean := False;
      Max_Align  : Natural := 8)
   is
   begin
      Cg_Expr.Composite.Emit_Record_Rep_Copy_Into (Ctx, Dst_Ptr, Dst_T, Src_Ptr, Src_T, Discs_Only, Max_Align);
   end Emit_Record_Rep_Copy_Into;

   function Emit_Subp_Call
     (Ctx       : in out Context;
      Call_Node : TREE;
      Is_Func   : Boolean) return Expr_Val
   is
   begin
      return Cg_Expr.Call.Emit_Subp_Call (Ctx, Call_Node, Is_Func);
   end Emit_Subp_Call;

   function Emit_Expr (Ctx : in out Context; Node : TREE; Target_Type : TREE := (0, 0, 0)) return Expr_Val is
      Res : Expr_Val;
      K   : constant NODE_NAME := KIND (Node);
   begin
      -- Return pre-evaluated expression value (e.g. non-discriminant expr in record comp constraint, or 'STORAGE_SIZE: P3-6.6)
      if Try_Load_Saved_Expr (Ctx, Node, Res) then
         return Res;
      end if;
      case K is
         when DN_NUMERIC_LITERAL =>
            declare
               Val_N : constant TREE := D (SM_VALUE, Node);
               ET_N  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
            begin
               if Is_Void_Tree (Val_N) then
                  -- LRM 2.4 / 4.9 (LEX-001): DIANA's universal number representation
                  -- (~984 digits) overflowed to CONST_VOID. Distinguish huge positive-
                  -- exponent overflow (raise Constraint_Error/Numeric_Error) from
                  -- tiny negative-exponent underflow (evaluates to 0.0).
                  declare
                     NR       : constant TREE := D (LX_NUMREP, Node);
                     Txt      : constant String := (if not Is_Void_Tree (NR) then PRINTNAME (NR) else "");
                     Has_Hash : Boolean := False;
                     Has_NZ   : Boolean := False;
                     Neg_Exp  : Boolean := False;
                     Seen_H   : Natural := 0;
                     In_Exp   : Boolean := False;
                  begin
                     for I in Txt'Range loop
                        if Txt (I) = '#' or else Txt (I) = ':' then
                           Has_Hash := True;
                           exit;
                        end if;
                     end loop;
                     for I in Txt'Range loop
                        declare
                           C : constant Character := Txt (I);
                        begin
                           if C = '#' or else C = ':' then
                              Seen_H := Seen_H + 1;
                           elsif (not Has_Hash or else Seen_H >= 2) and then (C = 'E' or else C = 'e') then
                              In_Exp := True;
                           elsif In_Exp then
                              if C = '-' then
                                 Neg_Exp := True;
                              end if;
                              exit;
                           elsif (not Has_Hash and then Seen_H = 0) or else (Has_Hash and then Seen_H = 1) then
                              if (C in '1' .. '9') or else (C in 'A' .. 'F') or else (C in 'a' .. 'f') then
                                 Has_NZ := True;
                              end if;
                           end if;
                        end;
                     end loop;
                     if Has_NZ and then not Neg_Exp then
                        declare
                           Use_T : constant TREE := (if not Is_Void_Tree (Target_Type) then Target_Type else ET_N);
                           TI    : constant Type_Info := Get_Type_Info (Ctx, Use_T);
                           PT    : constant String :=
                             (if Length (TI.Pir_Type) > 0 then To_String (TI.Pir_Type) else "i32");
                           R     : constant String := Next_Reg (Ctx.E, "nov");
                           L_Un  : constant String := Next_Label (Ctx.E, "nov_u");
                        begin
                           Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                           Emit_Label (Ctx.E, L_Un);
                           if PT = "f32" or else PT = "f64" then
                              Emit_Inst (Ctx.E, R & " = const." & PT & " 0.0");
                           else
                              Emit_Inst (Ctx.E, R & " = const." & PT & " 0");
                           end if;
                           Res.Kind     := EK_Scalar;
                           Res.Reg      := To_Unbounded_String (R);
                           Res.Pir_Type := To_Unbounded_String (PT);
                           Res.Ada_Type := Use_T;
                           Res.Align    := TI.Align;
                           return Res;
                        end;
                     end if;
                  end;
               end if;
               return Emit_Static_Scalar_Value (Ctx, Val_N, ET_N, Target_Type, "c");
            end;

         when DN_NULL_ACCESS =>
            declare
               ET : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               R  : constant String := Next_Reg (Ctx.E, "nil");
            begin
               Emit_Inst (Ctx.E, R & " = const.ptr 0");
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String ("ptr");
               Res.Ada_Type := ET;
               Res.Align    := 8;
               return Res;
            end;

         when DN_STRING_LITERAL =>
            declare
               Raw  : constant String := Sym_Name (Node);
               Text : constant String := Decode_Ada_String_Lit (Raw);
               Len  : constant Natural := Text'Length;
               Sym  : constant String := "@__ada_str_" & Img (Next_Sym_Id (Ctx.E));
               AR   : constant String := Next_Reg (Ctx.E, "sp");
               ET   : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
            begin
               if not Is_Void_Tree (Target_Type) then
                  declare
                     TT : constant TREE := Subst_Resolve_Type (Ctx, Target_Type);
                  begin
                     if Is_Void_Tree (ET)
                       or else (not Is_Void_Tree (TT) and then KIND (TT) = DN_CONSTRAINED_ARRAY
                                and then KIND (Resolve_Type_Spec (ET)) /= DN_CONSTRAINED_ARRAY)
                     then
                        ET := TT;
                     end if;
                  end;
               end if;
               declare
                  ATI        : constant Type_Info := (if not Is_Void_Tree (ET) then Get_Type_Info (Ctx, ET) else (others => <>));
                  Comp_T     : constant TREE := (if ATI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then ATI.Elem_Type else CONST_VOID);
                  Comp_BT    : constant TREE := Resolve_Type_Spec (Base_Type_Spec (Comp_T));
                  Comp_TI    : constant Type_Info := (if not Is_Void_Tree (Comp_T) then Get_Type_Info (Ctx, Comp_T) else (others => <>));
                  Elem_Bytes : constant Natural :=
                    (if not Is_Void_Tree (Comp_T) and then Comp_TI.Byte_Size in 1 | 2 | 4 | 8
                     then Comp_TI.Byte_Size else 1);
                  Mapped     : String (1 .. Len * Elem_Bytes) := (others => Character'Val (0));
                  Out_Of_Range : Boolean := False;

                  procedure Put_Elem_Bytes (Idx : Positive; Val : Integer_64) is
                     U : Unsigned_64 := Unsigned_64'Mod (Val);
                     Base : constant Natural := (Idx - 1) * Elem_Bytes;
                  begin
                     for B in 1 .. Elem_Bytes loop
                        Mapped (Base + B) := Character'Val (Natural (U and 16#FF#));
                        U := Shift_Right (U, 8);
                     end loop;
                  end Put_Elem_Bytes;
               begin
                  if Elem_Bytes = 1 then
                     Mapped := Text;
                  else
                     for I in 1 .. Len loop
                        Put_Elem_Bytes (I, Integer_64 (Character'Pos (Text (I))));
                     end loop;
                  end if;
                  -- Check user-defined character enum mapping & component subtype bounds (c42006a, P3-3.17, P6-W4.8)
                  if not Is_Void_Tree (Comp_BT) and then KIND (Comp_BT) = DN_ENUMERATION then
                     declare
                        Is_Std_Char : constant Boolean := Is_Character_Type (Comp_BT) and then Sym_Name (D (XD_SOURCE_NAME, Comp_BT)) = "CHARACTER";
                        C_St : Boolean := False;
                        C_Lo, C_Hi : Integer_64 := 0;
                     begin
                        Get_Discrete_Bounds (Comp_T, C_St, C_Lo, C_Hi);
                        for I in 1 .. Len loop
                           declare
                              Pos : Integer_64 := Integer_64 (Character'Pos (Text (I)));
                           begin
                              if not Is_Std_Char then
                                 -- Look up character literal in SM_LITERAL_S
                                 declare
                                    Lits : SEQ_TYPE := LIST (D (SM_LITERAL_S, Comp_BT));
                                    Lit  : TREE;
                                    Found : Boolean := False;
                                    Target_Lit : constant String := "'" & Text (I) & "'";
                                 begin
                                    while not IS_EMPTY (Lits) loop
                                       POP (Lits, Lit);
                                       if KIND (Lit) = DN_CHARACTER_ID and then Sym_Name (Lit) = Target_Lit then
                                          Pos := Integer_64 (DI (SM_POS, Lit));
                                          Found := True;
                                          exit;
                                       end if;
                                    end loop;
                                    if Found then
                                       declare
                                          Rep_BT  : constant TREE := Find_Enum_Rep_Type (Ctx, Comp_T);
                                          Store_V : Integer_64 := Pos;
                                       begin
                                          if not Is_Void_Tree (Rep_BT) then
                                             declare
                                                RLs : SEQ_TYPE := LIST (D (SM_LITERAL_S, Rep_BT));
                                                RL  : TREE;
                                             begin
                                                while not IS_EMPTY (RLs) loop
                                                   POP (RLs, RL);
                                                   if Integer_64 (DI (SM_POS, RL)) = Pos and then Has_Static_Val (D (SM_REP, RL)) then
                                                      Store_V := Eval_Int64 (D (SM_REP, RL));
                                                      exit;
                                                   end if;
                                                end loop;
                                             end;
                                          end if;
                                          if Elem_Bytes = 1 and then (Store_V < -128 or else Store_V > 255) then
                                             Out_Of_Range := True;
                                          else
                                             Put_Elem_Bytes (I, Store_V);
                                          end if;
                                       end;
                                    else
                                       Out_Of_Range := True;
                                    end if;
                                 end;
                              end if;
                              if C_St then
                                 if Pos < C_Lo or else Pos > C_Hi then
                                    Out_Of_Range := True;
                                 end if;
                              elsif Ctx.Enable_Checks and then not Out_Of_Range then
                                 -- P3-3.17: Dynamic character component subtype bounds check!
                                 declare
                                    CPT : constant String := To_String (Comp_TI.Pir_Type);
                                    CR  : constant String := Emit_Int_Const (Ctx, Pos, CPT, "slc");
                                 begin
                                    Emit_Range_Check (Ctx, CR, CPT, Comp_T);
                                 end;
                              end if;
                           end;
                        end loop;
                        if Ctx.Enable_Checks and then Out_Of_Range then
                           Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                           declare
                              Unr : constant String := Next_Label (Ctx.E, "sl_u");
                           begin
                              Emit_Label (Ctx.E, Unr);
                           end;
                        end if;
                     end;
                  end if;

                  declare
                     Pad_Buf : Unbounded_String;
                  begin
                     for B in 1 .. Elem_Bytes loop
                        Append (Pad_Buf, "\0");
                     end loop;
                     Add_Data_Decl (Ctx.E, Sym,
                       Sym & " = data align " & Img (Elem_Bytes) & " { """ &
                       Escape_Pir_String (Mapped) & To_String (Pad_Buf) & """ }");
                  end;
                  Emit_Inst (Ctx.E, AR & " = addr " & Sym);

                  declare
                     Raw_Idx_T : constant TREE :=
                       (if ATI.Kind in TK_Constrained_Array | TK_Unconstrained_Array and then ATI.NDims = 1
                        then ATI.Dims (1).Idx_Type else CONST_VOID);
                     Idx_T : TREE := Raw_Idx_T;
                     Idx_Lo, Idx_Hi : Unbounded_String;
                     F_R : Unbounded_String;
                     L_R : Unbounded_String;
                  begin
                     if not Is_Void_Tree (Idx_T) and then Expr_Has_Unbound_Discr (Ctx, Idx_T) then
                        declare
                           BTI : constant Type_Info := Get_Type_Info (Ctx, Base_Type_Spec (ET));
                        begin
                           if BTI.Kind in TK_Constrained_Array | TK_Unconstrained_Array and then BTI.NDims >= 1 then
                              Idx_T := BTI.Dims (1).Idx_Type;
                           else
                              Idx_T := CONST_VOID;
                           end if;
                        end;
                     end if;
                     if not Is_Void_Tree (Idx_T) then
                        Emit_Index_Bounds (Ctx, Idx_T, Idx_Lo, Idx_Hi);
                        F_R := Idx_Lo;
                        L_R := To_Unbounded_String
                          (Emit_Range_End_Checked_I64 (Ctx, To_String (Idx_Lo), Integer_64 (Len), To_String (Idx_Hi), Idx_T));
                     else
                        declare
                           FR0 : constant String := Next_Reg (Ctx.E, "sf");
                           LR0 : constant String := Next_Reg (Ctx.E, "sl");
                        begin
                           Emit_Inst (Ctx.E, FR0 & " = const.i64 1");
                           Emit_Inst (Ctx.E, LR0 & " = const.i64 " & Img (Len));
                           F_R := To_Unbounded_String (FR0);
                           L_R := To_Unbounded_String (LR0);
                        end;
                     end if;
                     Res.Kind           := EK_Slice;
                     Res.Reg            := To_Unbounded_String (AR);
                     Res.Pir_Type       := To_Unbounded_String ("ptr");
                     Res.Ada_Type       := ET;
                     Res.Align          := Elem_Bytes;
                     Res.NDims          := 1;
                     Res.First_Regs (1) := F_R;
                     Res.Last_Regs (1)  := L_R;
                     return Res;
                  end;
               end;
            end;

         when DN_USED_CHAR | DN_USED_OBJECT_ID =>
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Node)));
               ET  : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
            begin
               -- Enumeration / Character literal
               if KIND (Def) = DN_ENUMERATION_ID or else KIND (Def) = DN_CHARACTER_ID then
                  declare
                     TI  : constant Type_Info := Get_Type_Info (Ctx, ET);
                     Pos : constant Integer := DI (SM_POS, Def);
                     R   : constant String := Next_Reg (Ctx.E, "en");
                  begin
                     Emit_Inst (Ctx.E, R & " = const." & To_String (TI.Pir_Type) & " " & Img (Pos));
                     Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                     Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := ET; Res.Align := TI.Align;
                     return Res;
                  end;
               end if;

               -- Named number (DN_NUMBER_ID) or static constant (e.g. ASCII.LF)
               if KIND (Def) = DN_NUMBER_ID or else Has_Static_Val (D (SM_VALUE, Node)) then
                  declare
                     SV : constant TREE := D (SM_VALUE, Node);
                  begin
                     if Has_Static_Val (SV) then
                        return Emit_Static_Scalar_Value (Ctx, SV, ET, Target_Type, "nc");
                     elsif KIND (Def) = DN_NUMBER_ID and then not Is_Void_Tree (D (SM_INIT_EXP, Def)) then
                        return Emit_Expr (Ctx, D (SM_INIT_EXP, Def), Target_Type);
                     end if;
                  end;
               end if;

               -- Variable / Parameter / Constant in Var_Maps
               declare
                  Key : constant Unsigned_32 := Tree_Key (Def);
               begin
                  if Ctx.Vars.Contains (Key) then
                     return Emit_Var_Ref (Ctx, Ctx.Vars.Element (Key), Def, Load_Scalar => True);
                  end if;
               end;

               -- Fallback: external package global (or cross-unit bitfield renaming) via unified Emit_Load_Scalar_Target
               declare
                  BF_Found : Boolean := False;
                  BF_Ptr   : Unbounded_String;
                  BF_FE    : Field_Entry;
                  BF_CT    : TREE;
                  BF_VDef  : TREE;
               begin
                  Try_Resolve_Bitfield_Target (Ctx, Node, BF_Found, BF_Ptr, BF_FE, BF_CT, BF_VDef);
                  pragma Unreferenced (BF_VDef);
                  if BF_Found then
                     declare
                        BTI : constant Type_Info := Get_Type_Info (Ctx, BF_CT);
                        Tgt : Scalar_Target;
                     begin
                        Tgt.Dst_Ptr   := BF_Ptr;
                        Tgt.Inner_T   := BF_CT;
                        Tgt.Outer_T   := BF_CT;
                        Tgt.Is_BF     := True;
                        Tgt.BF_FE     := BF_FE;
                        Tgt.Inner_Pir := BTI.Pir_Type;
                        Tgt.Inner_Al  := BTI.Align;
                        Tgt.Is_Shared := Is_Shared_Object (Ctx, Node);
                        Res.Kind      := EK_Scalar;
                        Res.Reg       := To_Unbounded_String (Emit_Load_Scalar_Target (Ctx, Tgt));
                        Res.Pir_Type  := BTI.Pir_Type;
                        Res.Ada_Type  := BF_CT;
                        Res.Align     := BTI.Align;
                        return Res;
                     end;
                  end if;
               end;
               declare
                  LV : constant Expr_Val := Emit_LValue (Ctx, Node);
                  TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
               begin
                  if TI.Kind = TK_Scalar and then LV.Kind = EK_Addr then
                     declare
                        Tgt : Scalar_Target;
                     begin
                        Tgt.Dst_Ptr   := LV.Reg;
                        Tgt.Inner_T   := LV.Ada_Type;
                        Tgt.Outer_T   := LV.Ada_Type;
                        Tgt.Inner_Pir := TI.Pir_Type;
                        Tgt.Inner_Al  := TI.Align;
                        Tgt.Is_Shared := Is_Shared_Object (Ctx, Node);
                        Res.Kind      := EK_Scalar;
                        Res.Reg       := To_Unbounded_String (Emit_Load_Scalar_Target (Ctx, Tgt));
                        Res.Pir_Type  := TI.Pir_Type;
                        Res.Ada_Type  := LV.Ada_Type;
                        Res.Align     := TI.Align;
                        return Res;
                     end;
                  end if;
                  return LV;
               end;
            end;

         when DN_SELECTED =>
            declare
               Des : constant TREE := D (AS_DESIGNATOR, Node);
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
            begin
               -- Package.Constant / Package.Number / Package.Enum_Lit / Package.Object:
               -- Delegate to Emit_Expr so static constants, named numbers, and enum literals work!
               if KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID then
                  return Emit_Expr (Ctx, Des, Target_Type);
               end if;
               -- Check for packed bitfield component from DN_RECORD_REP (LRM 13.4)
               declare
                  Pfx_E : constant TREE := D (AS_NAME, Node);
                  Pfx_T_Static : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E));
                  Rec_T_Static : constant TREE :=
                    (if Is_Access_Type (Pfx_T_Static) then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T_Static))
                     else Pfx_T_Static);
                  Dummy_RT : constant Type_Info := Get_Type_Info (Ctx, Rec_T_Static);
                  pragma Unreferenced (Dummy_RT);
                  CK_BF : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T_Static, Def);
                  CT_BF : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Def));
               begin
                  if Ctx.Fields.Contains (CK_BF) and then Uses_Bitfield_Access (Ctx, Ctx.Fields.Element (CK_BF), CT_BF) then
                     declare
                        FE      : constant Field_Entry := Ctx.Fields.Element (CK_BF);
                        Base_LV : Expr_Val := Emit_LValue (Ctx, Pfx_E);
                        Rec_Ptr : Unbounded_String;
                        CT      : constant TREE := CT_BF;
                        CTI     : constant Type_Info := Get_Type_Info (Ctx, CT);
                     begin
                        Emit_Deref_Access_Val (Ctx, Base_LV, Pfx_E, Unpack_Uncon_Arr => False);
                        Rec_Ptr := Base_LV.Reg;
                        if CTI.Kind = TK_Scalar then
                           -- P3-6.3: Run variant discriminant check before bitfield load (LRM 4.1.3(16))
                           if FE.In_Union then
                              Emit_Variant_Check_For_Field (Ctx, To_String (Rec_Ptr), Rec_T_Static, Def, CK_BF);
                           end if;
                           declare
                              VR : constant String := Emit_Bitfield_Load (Ctx, To_String (Rec_Ptr), FE, CT);
                           begin
                              Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (VR);
                              Res.Pir_Type := CTI.Pir_Type; Res.Ada_Type := CT; Res.Align := CTI.Align;
                              return Res;
                           end;
                        end if;
                     end;
                  end if;
               end;
               declare
                  LV : constant Expr_Val := Emit_LValue (Ctx, Node);
                  TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
               begin
                  if LV.Kind = EK_Addr and then TI.Kind = TK_Scalar then
                     declare
                        R  : constant String := Next_Reg (Ctx.E, "ld");
                        DR : Unbounded_String;
                     begin
                        Emit_Inst (Ctx.E, R & " = load." & To_String (TI.Pir_Type) & " " & To_String (LV.Reg) & ", align " & Img (Natural'Max (1, LV.Align)));
                        DR := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, R, To_String (TI.Pir_Type), LV.Ada_Type));
                        Res.Kind := EK_Scalar; Res.Reg := DR;
                        Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := LV.Ada_Type; Res.Align := TI.Align;
                        return Res;
                     end;
                  end if;
                  return LV;
               end;
            end;

         when DN_INDEXED | DN_ALL | DN_SLICE =>
            declare
               LV : constant Expr_Val := Emit_LValue (Ctx, Node);
               TI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
            begin
               if LV.Kind = EK_Addr and then TI.Kind = TK_Scalar then
                  if LV.Is_Bit_Packed then
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Emit_Bit_Load (Ctx, To_String (LV.Reg), To_String (LV.Bit_Idx_Reg)));
                     Res.Pir_Type := TI.Pir_Type;
                     Res.Ada_Type := LV.Ada_Type;
                     Res.Align    := 1;
                     return Res;
                  end if;
                  declare
                     R  : constant String := Next_Reg (Ctx.E, "ld");
                     Al : constant Natural := Natural'Max (1, Natural'Min (TI.Align, Natural'Max (1, LV.Align)));
                     DR : Unbounded_String;
                  begin
                     Emit_Inst (Ctx.E, R & " = load." & To_String (TI.Pir_Type) & " " & To_String (LV.Reg) & ", align " & Img (Al));
                     DR := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, R, To_String (TI.Pir_Type), LV.Ada_Type));
                     Res.Kind := EK_Scalar; Res.Reg := DR;
                     Res.Pir_Type := TI.Pir_Type; Res.Ada_Type := LV.Ada_Type; Res.Align := Al;
                     return Res;
                  end;
               end if;
               return LV;
            end;

         when DN_FUNCTION_CALL | DN_NULLARY_CALL =>
            return Emit_Subp_Call (Ctx, Node, Is_Func => True);

         when DN_PARENTHESIZED =>
            declare
               Inner_P : constant TREE := D (AS_EXP, Node);
            begin
               -- P3-3.8 / P6-W4.3: Parenthesized array aggregate or string literal loses applicable index constraint (LRM 4.2(4), 4.3.2(5))
               if not Is_Void_Tree (Inner_P) and then KIND (Inner_P) in DN_AGGREGATE | DN_STRING_LITERAL
                 and then not Is_Void_Tree (Target_Type)
                 and then Get_Type_Info (Ctx, Target_Type).Kind in TK_Constrained_Array | TK_Unconstrained_Array
               then
                  return Emit_Expr (Ctx, Inner_P, CONST_VOID);
               end if;
               return Emit_Expr (Ctx, Inner_P, Target_Type);
            end;

         when DN_QUALIFIED =>
            declare
               ET    : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Node));
               Exp_N : constant TREE := D (AS_EXP, Node);
               E     : Expr_Val := Emit_Expr (Ctx, Exp_N, ET);
               ETI   : constant Type_Info := Get_Type_Info (Ctx, ET);
            begin
               if E.Kind = EK_Scalar then
                  if not Is_Access_Type (ET) then
                     E.Reg := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert (Ctx, To_String (E.Reg), E.Ada_Type, To_String (E.Pir_Type),
                          ET, To_String (ETI.Pir_Type), Check_Range => True));
                     E.Pir_Type := ETI.Pir_Type;
                     E.Ada_Type := ET;
                     E.Align    := ETI.Align;
                  else
                     Emit_Discriminant_Check (Ctx, To_String (E.Reg), ET, Is_Access => True);
                  end if;
               elsif ETI.Kind = TK_Record then
                  Emit_Discriminant_Check (Ctx, To_String (E.Reg), ET, Is_Access => False);
               elsif ETI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                  -- LRM 4.7(3) (c47007a, c48009d/e/f): qualified array checks EXACT bounds (no sliding!),
                  -- except string literals take their lower bound from ET'FIRST (so check length).
                  declare
                     Tgt : Expr_Val;
                     ND_A : constant Natural := Natural'Max (1, Natural'Min (ETI.NDims, Max_Array_Dims));
                  begin
                     Tgt.Kind := EK_Slice; Tgt.Ada_Type := ET; Tgt.NDims := ND_A;
                     for D_I in 1 .. ND_A loop
                        Emit_Index_Bounds (Ctx, ETI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
                     end loop;
                     if not Is_Void_Tree (Exp_N) and then KIND (Exp_N) = DN_STRING_LITERAL then
                        Emit_Array_Length_Check (Ctx, Tgt, E, ND_A);
                     else
                        declare
                           EV_W : constant Array_View := Resolve_Array_View (Ctx, E);
                        begin
                           Emit_Exact_Bounds_Check (Ctx, EV_W.Firsts, EV_W.Lasts, Tgt.First_Regs, Tgt.Last_Regs, ND_A);
                        end;
                     end if;
                  end;
               end if;
               return E;
            end;

         when DN_CONVERSION =>
            declare
               ET  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               Inner_E : constant TREE := D (AS_EXP, Node);
            begin
               -- Exact static universal_integer/universal_real conversion (e.g. Long_Float(2**100), Long_Integer(2**63))
               if ETI.Kind = TK_Scalar and then not Is_Void_Tree (Inner_E)
                 and then KIND (Inner_E) in CLASS_EXP
                 and then Has_Static_Val (Safe_SM_Value (Inner_E))
                 and then (Is_Float_Type (ET) or else Is_Fixed_Type (ET) or else Is_Discrete_Type (ET))
               then
                  declare
                     In_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Inner_E));
                  begin
                     if not Is_Void_Tree (In_T)
                       and then KIND (In_T) in DN_UNIVERSAL_INTEGER | DN_UNIVERSAL_REAL | DN_ANY_INTEGER | DN_ANY_REAL
                     then
                        declare
                           R_St : constant Expr_Val :=
                             Emit_Static_Scalar_Value (Ctx, Safe_SM_Value (Inner_E), ET, ET, "ucv");
                        begin
                           Emit_Range_Check (Ctx, To_String (R_St.Reg), To_String (R_St.Pir_Type), ET);
                           return R_St;
                        end;
                     end if;
                  end;
               end if;
               -- P3-2.4: Exact __int128/u256 fixed-point multiplication/division for Fixed/Int(F1 * F2) / (F1 / F2)
               -- avoids 53-bit f64 precision loss on 64-bit fixed-point types!
               if ETI.Kind = TK_Scalar and then (Is_Fixed_Type (ET) or else Is_Discrete_Type (ET))
                 and then not Is_Void_Tree (Inner_E)
               then
                  declare
                     U_E : TREE := Inner_E;
                  begin
                     while not Is_Void_Tree (U_E) and then KIND (U_E) = DN_PARENTHESIZED loop
                        U_E := D (AS_EXP, U_E);
                     end loop;
                     if not Is_Void_Tree (U_E) and then KIND (U_E) = DN_FUNCTION_CALL then
                        declare
                           FN_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, U_E))));
                           NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, U_E);
                           PL     : SEQ_TYPE :=
                             (if not Is_Void_Tree (NP) and then not IS_EMPTY (LIST (NP))
                              then LIST (NP)
                              else LIST (D (AS_GENERAL_ASSOC_S, U_E)));
                           A1, A2 : TREE := CONST_VOID;
                        begin
                           if not Is_Void_Tree (FN_Def) and then KIND (FN_Def) = DN_BLTN_OPERATOR_ID
                             and then (DI (SM_OPERATOR, FN_Def) = 15 or else DI (SM_OPERATOR, FN_Def) = 16)
                           then
                              if not IS_EMPTY (PL) then POP (PL, A1); end if;
                              if not IS_EMPTY (PL) then POP (PL, A2); end if;
                              if not Is_Void_Tree (A1) and then KIND (A1) in DN_ASSOC | DN_NAMED then A1 := D (AS_EXP, A1); end if;
                              if not Is_Void_Tree (A2) and then KIND (A2) in DN_ASSOC | DN_NAMED then A2 := D (AS_EXP, A2); end if;
                              if not Is_Void_Tree (A1) and then not Is_Void_Tree (A2)
                                and then KIND (A1) in CLASS_EXP and then KIND (A2) in CLASS_EXP
                              then
                                 declare
                                    T1 : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, A1));
                                    T2 : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, A2));
                                    Ok1, Ok2, OkT : Boolean;
                                    N1, D1, N2, D2, NT, DT : Integer_64;
                                 begin
                                    if Is_Fixed_Type (T1) and then Is_Fixed_Type (T2) then
                                       Fixed_Small_Rational (T1, Ok1, N1, D1);
                                       Fixed_Small_Rational (T2, Ok2, N2, D2);
                                       if Is_Fixed_Type (ET) then
                                          Fixed_Small_Rational (ET, OkT, NT, DT);
                                       else
                                          OkT := True; NT := 1; DT := 1;
                                       end if;
                                       if Ok1 and then Ok2 and then OkT then
                                          declare
                                             Is_Mul : constant Boolean := DI (SM_OPERATOR, FN_Def) = 15;
                                             -- Mul: (a*b) * (N1/D1)*(N2/D2)/(NT/DT) = (a*b) * (N1*N2*DT)/(D1*D2*NT)
                                             -- Div: (a/b) * (N1/D1)/(N2/D2)/(NT/DT) = (a/b) * (N1*D2*DT)/(D1*N2*NT)
                                             F1 : Unsigned_64 := Unsigned_64 (N1);
                                             F2 : Unsigned_64 := (if Is_Mul then Unsigned_64 (N2) else Unsigned_64 (D2));
                                             F3 : Unsigned_64 := Unsigned_64 (DT);
                                             G1 : Unsigned_64 := Unsigned_64 (D1);
                                             G2 : Unsigned_64 := (if Is_Mul then Unsigned_64 (D2) else Unsigned_64 (N2));
                                             G3 : Unsigned_64 := Unsigned_64 (NT);
                                             procedure Cancel (X, Y : in out Unsigned_64) is
                                                A : Unsigned_64 := X;
                                                B : Unsigned_64 := Y;
                                                T : Unsigned_64;
                                             begin
                                                while B /= 0 loop T := A mod B; A := B; B := T; end loop;
                                                if A > 1 then X := X / A; Y := Y / A; end if;
                                             end Cancel;
                                             procedure Combine_Two (A, B, C : in out Unsigned_64; Ok_2 : out Boolean) is
                                                Max63 : constant Unsigned_64 := Unsigned_64 (Integer_64'Last);
                                             begin
                                                if A <= Max63 / B then
                                                   A := A * B; B := C; C := 1; Ok_2 := True;
                                                elsif A <= Max63 / C then
                                                   A := A * C; C := 1; Ok_2 := True;
                                                elsif B <= Max63 / C then
                                                   B := B * C; C := 1; Ok_2 := True;
                                                else
                                                   Ok_2 := False;
                                                end if;
                                             end Combine_Two;
                                             F_Fits1, G_Fits1 : Boolean;
                                             F_Fits2, G_Fits2 : Boolean := False;
                                          begin
                                             Cancel (F1, G1); Cancel (F1, G2); Cancel (F1, G3);
                                             Cancel (F2, G1); Cancel (F2, G2); Cancel (F2, G3);
                                             Cancel (F3, G1); Cancel (F3, G2); Cancel (F3, G3);
                                             F_Fits1 := F1 <= Unsigned_64 (Integer_64'Last) / F2
                                               and then F1 * F2 <= Unsigned_64 (Integer_64'Last) / F3;
                                             G_Fits1 := G1 <= Unsigned_64 (Integer_64'Last) / G2
                                               and then G1 * G2 <= Unsigned_64 (Integer_64'Last) / G3;
                                             if F_Fits1 and then G_Fits1 then
                                                declare
                                                   SNum : constant Integer_64 := Integer_64 (F1 * F2 * F3);
                                                   SDen : constant Integer_64 := Integer_64 (G1 * G2 * G3);
                                                   V1   : constant Expr_Val := Emit_Expr (Ctx, A1);
                                                   V2   : constant Expr_Val := Emit_Expr (Ctx, A2);
                                                   A64  : constant String := Emit_Int_Convert (Ctx, To_String (V1.Reg), To_String (V1.Pir_Type), "i64");
                                                   B64  : constant String := Emit_Int_Convert (Ctx, To_String (V2.Reg), To_String (V2.Pir_Type), "i64");
                                                   DPT  : constant String := To_String (ETI.Pir_Type);
                                                   Chk  : constant String := (if Ctx.Enable_Checks then "1" else "0");
                                                   MinB, MaxB : Long_Long_Integer;
                                                   Fn_S : constant String := (if Is_Mul then "@__ada_fixed_mul_i64" else "@__ada_fixed_div_i64");
                                                   V64  : Unbounded_String;
                                                   R_F  : Unbounded_String;
                                                begin
                                                   Get_Pir_Int_Bounds (DPT, Is_Unsigned => Is_Unsigned_Scalar (ET, DPT), Min_Val => MinB, Max_Val => MaxB);
                                                   Emit_Call_Or_Invoke (Ctx, Fn_S,
                                                     A64 & ", " & B64 & ", " &
                                                     Img (Long_Long_Integer (SNum)) & ", " & Img (Long_Long_Integer (SDen)) & ", " &
                                                     Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                                                   R_F := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", DPT));
                                                   Emit_Range_Check (Ctx, To_String (R_F), DPT, ET);
                                                   Res.Kind     := EK_Scalar;
                                                   Res.Reg      := R_F;
                                                   Res.Pir_Type := ETI.Pir_Type;
                                                   Res.Ada_Type := ET;
                                                   Res.Align    := ETI.Align;
                                                   return Res;
                                                end;
                                             else
                                                Combine_Two (F1, F2, F3, F_Fits2);
                                                Combine_Two (G1, G2, G3, G_Fits2);
                                                if F_Fits2 and then G_Fits2 then
                                                   declare
                                                      V1   : constant Expr_Val := Emit_Expr (Ctx, A1);
                                                      V2   : constant Expr_Val := Emit_Expr (Ctx, A2);
                                                      A64  : constant String := Emit_Int_Convert (Ctx, To_String (V1.Reg), To_String (V1.Pir_Type), "i64");
                                                      B64  : constant String := Emit_Int_Convert (Ctx, To_String (V2.Reg), To_String (V2.Pir_Type), "i64");
                                                      DPT  : constant String := To_String (ETI.Pir_Type);
                                                      Chk  : constant String := (if Ctx.Enable_Checks then "1" else "0");
                                                      MinB, MaxB : Long_Long_Integer;
                                                      Fn_S : constant String := (if Is_Mul then "@__ada_fixed_mul_rat_i64" else "@__ada_fixed_div_rat_i64");
                                                      V64  : Unbounded_String;
                                                      R_F  : Unbounded_String;
                                                   begin
                                                      Get_Pir_Int_Bounds (DPT, Is_Unsigned => Is_Unsigned_Scalar (ET, DPT), Min_Val => MinB, Max_Val => MaxB);
                                                      Emit_Call_Or_Invoke (Ctx, Fn_S,
                                                        A64 & ", " & B64 & ", " &
                                                        Img (Long_Long_Integer (F1)) & ", " & Img (Long_Long_Integer (F2)) & ", " &
                                                        Img (Long_Long_Integer (G1)) & ", " & Img (Long_Long_Integer (G2)) & ", " &
                                                        Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                                                      R_F := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", DPT));
                                                      Emit_Range_Check (Ctx, To_String (R_F), DPT, ET);
                                                      Res.Kind     := EK_Scalar;
                                                      Res.Reg      := R_F;
                                                      Res.Pir_Type := ETI.Pir_Type;
                                                      Res.Ada_Type := ET;
                                                      Res.Align    := ETI.Align;
                                                      return Res;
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
               declare
                  Pass_Tgt : constant TREE :=
                    (if ETI.Kind = TK_Scalar and then not Is_Void_Tree (Inner_E)
                       and then KIND (Inner_E) in CLASS_EXP
                       and then not Is_Void_Tree (D (SM_EXP_TYPE, Inner_E))
                       and then KIND (Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Inner_E)))
                                  in DN_UNIVERSAL_REAL | DN_UNIVERSAL_INTEGER | DN_ANY_REAL | DN_ANY_INTEGER
                     then ET else CONST_VOID);
                  Src : constant Expr_Val := Emit_Expr (Ctx, Inner_E, Pass_Tgt);
                  ST  : constant TREE := Subst_Resolve_Type (Ctx, Src.Ada_Type);
               begin
               if ETI.Kind /= TK_Scalar then
                  return Emit_Composite_Conversion (Ctx, Src, ET);
               end if;
               if Is_Access_Type (ET) then
                  Emit_Discriminant_Check (Ctx, To_String (Src.Reg), ET, Is_Access => True);
                  Res.Kind     := EK_Scalar;
                  Res.Reg      := Src.Reg;
                  Res.Ada_Type := ET;
                  Res.Pir_Type := ETI.Pir_Type;
                  Res.Align    := ETI.Align;
                  return Res;
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := ET;
               Res.Pir_Type := ETI.Pir_Type;
               Res.Align    := ETI.Align;

               Res.Reg := To_Unbounded_String
                 (Emit_Typed_Scalar_Convert
                    (Ctx, To_String (Src.Reg), ST, To_String (Src.Pir_Type),
                     ET, To_String (ETI.Pir_Type), Check_Range => True));
               return Res;
               end;
            end;

         when DN_SHORT_CIRCUIT =>
            declare
               Is_And : constant Boolean := KIND (D (AS_SHORT_CIRCUIT_OP, Node)) = DN_AND_THEN;
               Res_T  : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               Res_TI : constant Type_Info := Get_Type_Info (Ctx, Res_T);
               L      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Node));
               L_I8   : constant String :=
                 (if To_String (L.Pir_Type) = "i8" then To_String (L.Reg)
                  else Emit_Int_Convert (Ctx, To_String (L.Reg), To_String (L.Pir_Type), "i8", Is_Unsigned => True));
               L_Rhs  : constant String := Next_Label (Ctx.E, "sc_rhs");
               L_End  : constant String := Next_Label (Ctx.E, "sc_end");
               OutR   : constant String := Next_Reg (Ctx.E, "sc");
            begin
               if Is_And then
                  Emit_Term (Ctx.E, "br " & L_I8 & ", " & L_Rhs & ", " & L_End & "(0)");
               else
                  Emit_Term (Ctx.E, "br " & L_I8 & ", " & L_End & "(1), " & L_Rhs);
               end if;
               Emit_Label (Ctx.E, L_Rhs);
               declare
                  R_V  : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Node));
                  R_I8 : constant String :=
                    (if To_String (R_V.Pir_Type) = "i8" then To_String (R_V.Reg)
                     else Emit_Int_Convert (Ctx, To_String (R_V.Reg), To_String (R_V.Pir_Type), "i8", Is_Unsigned => True));
               begin
                  Emit_Term (Ctx.E, "jmp " & L_End & "(" & R_I8 & ")");
               end;
               Emit_Label (Ctx.E, L_End, OutR & ": i8");
               Res.Kind     := EK_Scalar;
               if To_String (Res_TI.Pir_Type) /= "i8" and then Res_TI.Kind = TK_Scalar then
                  Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, OutR, "i8", To_String (Res_TI.Pir_Type), Is_Unsigned => True));
                  Res.Pir_Type := Res_TI.Pir_Type;
                  Res.Align    := Res_TI.Align;
               else
                  Res.Reg      := To_Unbounded_String (OutR);
                  Res.Pir_Type := To_Unbounded_String ("i8");
                  Res.Align    := 1;
               end if;
               Res.Ada_Type := Res_T;
               return Res;
            end;

         when DN_RANGE_MEMBERSHIP =>
            declare
               Is_Not : constant Boolean := KIND (D (AS_MEMBERSHIP_OP, Node)) = DN_NOT_IN;
               V      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Node));
               RT, RL, RH : Unbounded_String;
               VC     : Unbounded_String;
               C1     : constant String := Next_Reg (Ctx.E, "m1");
               C2     : constant String := Next_Reg (Ctx.E, "m2");
               InR    : constant String := Next_Reg (Ctx.E, "min");
            begin
               Emit_Discrete_Range (Ctx, D (AS_RANGE, Node), RT, RL, RH);
               declare
                  PTS : constant String := To_String (RT);
               begin
                  if PTS = "f32" or else PTS = "f64" then
                     VC := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (V.Reg), To_String (V.Pir_Type), PTS,
                       Is_Unsigned => Is_Unsigned_Scalar (V.Ada_Type, To_String (V.Pir_Type))));
                     Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PTS & " " & To_String (VC) & ", " & To_String (RL));
                     Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PTS & " " & To_String (VC) & ", " & To_String (RH));
                  else
                     declare
                        Rng_N : constant TREE := D (AS_RANGE, Node);
                        Rng_T : constant TREE :=
                          (if not Is_Void_Tree (Rng_N) and then KIND (Rng_N) = DN_RANGE
                             and then not Is_Void_Tree (D (AS_EXP1, Rng_N))
                             and then KIND (D (AS_EXP1, Rng_N)) in CLASS_EXP
                           then Subst_Tree (Ctx, D (SM_EXP_TYPE, D (AS_EXP1, Rng_N)))
                           else V.Ada_Type);
                        V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
                        L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RL), PTS, Rng_T);
                        H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RH), PTS, Rng_T);
                     begin
                        Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & V64 & ", " & L64);
                        Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & V64 & ", " & H64);
                     end;
                  end if;
               end;
               Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
               if Is_Not then
                  declare
                     N : constant String := Next_Reg (Ctx.E, "mnot");
                  begin
                     Emit_Inst (Ctx.E, N & " = xor.i8 " & InR & ", 1");
                     Res.Reg := To_Unbounded_String (N);
                  end;
               else
                  Res.Reg := To_Unbounded_String (InR);
               end if;
               Res.Kind     := EK_Scalar;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Ada_Type := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               Res.Align    := 1;
               return Res;
            end;

         when DN_TYPE_MEMBERSHIP =>
            declare
               Is_Not : constant Boolean := KIND (D (AS_MEMBERSHIP_OP, Node)) = DN_NOT_IN;
               V      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Node));
               TS     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, Node))));
               St     : Boolean;
               Lo, Hi : Integer_64;
               InR    : constant String := Next_Reg (Ctx.E, "tmin");
               SR_PT, LR0, HR0 : Unbounded_String;
            begin
               Get_Discrete_Bounds (TS, St, Lo, Hi);
               if not Is_Void_Tree (TS) and then To_String (V.Pir_Type) /= "ptr"
                 and then not Is_Access_Type (TS) and then Try_Load_Saved_Range (Ctx, TS, SR_PT, LR0, HR0)
               then
                     declare
                        PT  : constant String := To_String (V.Pir_Type);
                        C1  : constant String := Next_Reg (Ctx.E, "tm1");
                        C2  : constant String := Next_Reg (Ctx.E, "tm2");
                     begin
                        if PT = "f32" or else PT = "f64" then
                           declare
                              L_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (LR0), To_String (SR_PT), PT);
                              H_R : constant String := Emit_Scalar_Coerce (Ctx, To_String (HR0), To_String (SR_PT), PT);
                           begin
                              Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PT & " " & To_String (V.Reg) & ", " & L_R);
                              Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PT & " " & To_String (V.Reg) & ", " & H_R);
                           end;
                        else
                           declare
                              V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), PT, V.Ada_Type);
                              L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LR0), To_String (SR_PT), TS);
                              H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (HR0), To_String (SR_PT), TS);
                           begin
                              Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & V64 & ", " & L64);
                              Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & V64 & ", " & H64);
                           end;
                        end if;
                        Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
                     end;
                  elsif St then
                  declare
                     V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), V.Ada_Type);
                     C1  : constant String := Next_Reg (Ctx.E, "tm1");
                     C2  : constant String := Next_Reg (Ctx.E, "tm2");
                  begin
                     Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & V64 & ", " & Img (Long_Long_Integer (Lo)));
                     Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & V64 & ", " & Img (Long_Long_Integer (Hi)));
                     Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
                  end;
               elsif not Is_Void_Tree (TS) and then KIND (TS) in DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED
                 and then not Is_Void_Tree (D (SM_RANGE, TS))
                 and then KIND (D (SM_RANGE, TS)) in DN_RANGE | DN_RANGE_ATTRIBUTE
               then
                  declare
                     Rng : constant TREE := D (SM_RANGE, TS);
                     PT  : constant String := To_String (V.Pir_Type);
                     Is_FP : constant Boolean := PT = "f32" or else PT = "f64";
                     L_R, H_R : Unbounded_String;
                     C1  : constant String := Next_Reg (Ctx.E, "tm1");
                     C2  : constant String := Next_Reg (Ctx.E, "tm2");

                     function Bound_Reg (EV : Expr_Val) return String is
                        SPT : constant String := To_String (EV.Pir_Type);
                     begin
                        if Is_FP then
                           return Emit_Scalar_Coerce (Ctx, To_String (EV.Reg), SPT, PT, Is_Unsigned => Is_Unsigned_Scalar (EV.Ada_Type, SPT));
                        elsif Is_Fixed_Type (TS) and then (SPT = "f64" or else SPT = "f32") then
                           declare
                              F64 : constant String := Emit_Scalar_Coerce (Ctx, To_String (EV.Reg), SPT, "f64");
                              Dv  : constant String := Next_Reg (Ctx.E, "fmbd");
                              V64 : Unbounded_String;
                           begin
                              Emit_Inst (Ctx.E, Dv & " = fdiv.f64 " & F64 & ", " & Format_Float64 (Fixed_Small (TS)));
                              Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
                                Dv & ", " & Img (Long_Long_Integer'First) & ", " & Img (Long_Long_Integer'Last) & ", 0", "i64", V64);
                              return To_String (V64);
                           end;
                        end if;
                        return Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), SPT, EV.Ada_Type);
                     end Bound_Reg;
                  begin
                     if KIND (Rng) = DN_RANGE then
                        declare
                           E1 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Rng), TS);
                           E2 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Rng), TS);
                        begin
                           L_R := To_Unbounded_String (Bound_Reg (E1));
                           H_R := To_Unbounded_String (Bound_Reg (E2));
                        end;
                     else
                        declare
                           RT2, LoR, HiR : Unbounded_String;
                        begin
                           Emit_Discrete_Range (Ctx, Rng, RT2, LoR, HiR);
                           if Is_FP then
                              L_R := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (LoR), To_String (RT2), PT));
                              H_R := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (HiR), To_String (RT2), PT));
                           else
                              L_R := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LoR), To_String (RT2), TS));
                              H_R := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (HiR), To_String (RT2), TS));
                           end if;
                        end;
                     end if;
                     if Is_FP then
                        Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PT & " " & To_String (V.Reg) & ", " & To_String (L_R));
                        Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PT & " " & To_String (V.Reg) & ", " & To_String (H_R));
                     else
                        declare
                           V64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), PT, V.Ada_Type);
                        begin
                           Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & V64 & ", " & To_String (L_R));
                           Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & V64 & ", " & To_String (H_R));
                        end;
                     end if;
                     Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
                  end;
               elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_ARRAY then
                  -- LRM 4.5.2(3): array membership checks exact matching of First and Last on every dimension!
                  declare
                     ATI : constant Type_Info := Get_Type_Info (Ctx, TS);
                     ND  : constant Natural := Natural'Max (1, Natural'Min (ATI.NDims, Max_Array_Dims));
                     Acc : Unbounded_String;
                  begin
                     for D_I in 1 .. ND loop
                        declare
                           VF, VL, TF, TL : Unbounded_String;
                           C1 : constant String := Next_Reg (Ctx.E, "am1");
                           C2 : constant String := Next_Reg (Ctx.E, "am2");
                           Both : constant String := Next_Reg (Ctx.E, "amb");
                        begin
                           Get_Array_Dim_Bounds (Ctx, V, D_I, VF, VL);
                           Emit_Index_Bounds (Ctx, ATI.Dims (D_I).Idx_Type, TF, TL);
                           Emit_Inst (Ctx.E, C1 & " = cmp_eq.i64 " & To_String (VF) & ", " & To_String (TF));
                           Emit_Inst (Ctx.E, C2 & " = cmp_eq.i64 " & To_String (VL) & ", " & To_String (TL));
                           Emit_Inst (Ctx.E, Both & " = and.i8 " & C1 & ", " & C2);
                           if D_I = 1 then
                              Acc := To_Unbounded_String (Both);
                           else
                              declare
                                 A2 : constant String := Next_Reg (Ctx.E, "ama");
                              begin
                                 Emit_Inst (Ctx.E, A2 & " = and.i8 " & To_String (Acc) & ", " & Both);
                                 Acc := To_Unbounded_String (A2);
                              end;
                           end if;
                        end;
                     end loop;
                     Emit_Inst (Ctx.E, InR & " = and.i8 " & To_String (Acc) & ", 1");
                  end;
               elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_RECORD then
                  -- LRM 4.5.2(3): record membership compares each discriminant field against TS's constraints
                  declare
                     Acc : constant Unbounded_String := Emit_Record_Disc_Matches (Ctx, To_String (V.Reg), TS);
                  begin
                     if Length (Acc) > 0 then
                        Emit_Inst (Ctx.E, InR & " = and.i8 " & To_String (Acc) & ", 1");
                     else
                        Emit_Inst (Ctx.E, InR & " = const.i8 1");
                     end if;
                  end;
               elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_ACCESS then
                  -- LRM 4.5.2(3): null satisfies any access subtype; non-null checks designated bounds/discriminants
                  declare
                     DesT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, TS));
                     IsN  : constant String := Next_Reg (Ctx.E, "amn");
                     L_Do : constant String := Next_Label (Ctx.E, "amd");
                     L_En : constant String := Next_Label (Ctx.E, "ame");
                     Acc  : Unbounded_String;
                  begin
                     Emit_Inst (Ctx.E, IsN & " = cmp_eq.ptr " & To_String (V.Reg) & ", 0");
                     Emit_Term (Ctx.E, "br " & IsN & ", " & L_En & "(1), " & L_Do);
                     Emit_Label (Ctx.E, L_Do);
                     if not Is_Void_Tree (DesT) and then KIND (DesT) = DN_CONSTRAINED_ARRAY
                       and then Is_Access_To_Uncon_Array (Ctx, TS)
                     then
                        declare
                           ATI : constant Type_Info := Get_Type_Info (Ctx, DesT);
                           ND  : constant Natural := Natural'Max (1, Natural'Min (ATI.NDims, Max_Array_Dims));
                           Unp : Expr_Val;
                        begin
                           Emit_Unpack_Arr_Desc (Ctx, To_String (V.Reg), DesT, Unp);
                           for D_I in 1 .. ND loop
                              declare
                                 TF, TL : Unbounded_String;
                                 C1 : constant String := Next_Reg (Ctx.E, "aa1");
                                 C2 : constant String := Next_Reg (Ctx.E, "aa2");
                                 Bo : constant String := Next_Reg (Ctx.E, "aab");
                              begin
                                 Emit_Index_Bounds (Ctx, ATI.Dims (D_I).Idx_Type, TF, TL);
                                 Emit_Inst (Ctx.E, C1 & " = cmp_eq.i64 " & To_String (Unp.First_Regs (D_I)) & ", " & To_String (TF));
                                 Emit_Inst (Ctx.E, C2 & " = cmp_eq.i64 " & To_String (Unp.Last_Regs (D_I)) & ", " & To_String (TL));
                                 Emit_Inst (Ctx.E, Bo & " = and.i8 " & C1 & ", " & C2);
                                 if D_I = 1 then Acc := To_Unbounded_String (Bo);
                                 else
                                    declare
                                       A2 : constant String := Next_Reg (Ctx.E, "aaa");
                                    begin
                                       Emit_Inst (Ctx.E, A2 & " = and.i8 " & To_String (Acc) & ", " & Bo);
                                       Acc := To_Unbounded_String (A2);
                                    end;
                                 end if;
                              end;
                           end loop;
                        end;
                     elsif not Is_Void_Tree (DesT) and then KIND (DesT) = DN_CONSTRAINED_RECORD then
                        Acc := Emit_Record_Disc_Matches (Ctx, To_String (V.Reg), DesT);
                     end if;
                     if Length (Acc) = 0 then
                        Acc := To_Unbounded_String ("1");
                     end if;
                     Emit_Term (Ctx.E, "jmp " & L_En & "(" & To_String (Acc) & ")");
                     Emit_Label (Ctx.E, L_En, InR & ": i8");
                  end;
               else
                  Emit_Inst (Ctx.E, InR & " = const.i8 1");
               end if;
               if Is_Not then
                  declare
                     N : constant String := Next_Reg (Ctx.E, "tmnot");
                  begin
                     Emit_Inst (Ctx.E, N & " = xor.i8 " & InR & ", 1");
                     Res.Reg := To_Unbounded_String (N);
                  end;
               else
                  Res.Reg := To_Unbounded_String (InR);
               end if;
               Res.Kind     := EK_Scalar;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Ada_Type := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
               Res.Align    := 1;
               return Res;
            end;

         when DN_ATTRIBUTE =>
            return Emit_Attribute (Ctx, Node, Target_Type);

         when DN_AGGREGATE =>
            declare
               ET  : TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Node));
            begin
               if Is_Void_Tree (ET) or else Is_Unconstrained_Array (ET) then
                  if not Is_Void_Tree (Target_Type) then
                     ET := Subst_Tree (Ctx, Target_Type);
                  end if;
               end if;
               if not Is_Void_Tree (ET) and then KIND (Subst_Resolve_Type (Ctx, ET)) = DN_CONSTRAINED_ARRAY
                 and then Expr_Has_Unbound_Discr (Ctx, Subst_Resolve_Type (Ctx, ET))
               then
                  ET := Subst_Base_Type (Ctx, ET);
               end if;
               declare
                  TI  : constant Type_Info := Get_Type_Info (Ctx, ET);
               begin
                  if TI.Kind = TK_Unconstrained_Array
                    or else TI.Kind = TK_Constrained_Array
                  then
                     -- Dynamic / unconstrained array aggregate (1D..4D) in expression position:
                     -- compute bounds across all dims, allocate on Secondary Stack, initialize, return EK_Slice!
                     declare
                        ETI    : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
                        Is_DE  : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
                        EAl    : constant Natural := (if Is_DE then 8 else Natural'Max (1, ETI.Align));
                        ESz    : constant Natural := Elem_Storage_Size (ETI);
                        ND     : constant Natural := Natural'Max (1, Natural'Min (TI.NDims, Max_Array_Dims));
                        Firsts : Str_Array_4;
                        Lasts  : Str_Array_4;
                        Tot64  : Unbounded_String;
                        Byt    : constant String := Next_Reg (Ctx.E, "agby");
                        Buf_U  : Unbounded_String;
                        Has_Others : Boolean := False;
                        Temp_Rng_Keys : U32_Vecs.Vector;
                        Temp_Exp_Keys : U32_Vecs.Vector;
                        Base_TI       : constant Type_Info := Get_Type_Info (Ctx, Resolve_Type_Spec (Base_Type_Spec (ET)));
                     begin
                        -- P6-W4.4: Track OTHERS per dimension so outer non-OTHERS dimensions still run Pass-1 bounds!
                        declare
                           Dim_Has_Others : Bool_Array_4 := (others => False);
                           All_Dims_Others : Boolean := True;

                           procedure Scan_Dim_Others (AN : TREE; Cur_D : Natural) is
                           begin
                              if Cur_D > ND or else Is_Void_Tree (AN) or else KIND (AN) /= DN_AGGREGATE then
                                 return;
                              end if;
                              declare
                                 AL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, AN));
                                 IT : TREE;
                              begin
                                 while not IS_EMPTY (AL) loop
                                    POP (AL, IT);
                                    if KIND (IT) = DN_ASSOC or else KIND (IT) = DN_NAMED then
                                       declare
                                          CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, IT));
                                          Ch : TREE;
                                       begin
                                          while not IS_EMPTY (CS) loop
                                             POP (CS, Ch);
                                             if KIND (Ch) = DN_CHOICE_OTHERS then
                                                Dim_Has_Others (Cur_D) := True;
                                             end if;
                                          end loop;
                                       end;
                                       if Cur_D < ND then
                                          Scan_Dim_Others (D (AS_EXP, IT), Cur_D + 1);
                                       end if;
                                    else
                                       if Cur_D < ND then
                                          Scan_Dim_Others (IT, Cur_D + 1);
                                       end if;
                                    end if;
                                 end loop;
                              end;
                           end Scan_Dim_Others;
                        begin
                           Scan_Dim_Others (Node, 1);
                           for D_I in 1 .. ND loop
                              if not Dim_Has_Others (D_I) then
                                 All_Dims_Others := False;
                              end if;
                           end loop;
                           Has_Others := All_Dims_Others;
                           if TI.Kind = TK_Constrained_Array and then Has_Others then
                              for D_I in 1 .. ND loop
                                 Emit_Index_Bounds (Ctx, TI.Dims (D_I).Idx_Type, Firsts (D_I), Lasts (D_I));
                              end loop;
                           else
                              Emit_Agg_Pass1_Bounds (Ctx, Node, TI, Base_TI, ND, Firsts, Lasts, Temp_Rng_Keys, Temp_Exp_Keys,
                                Others_Dims => Dim_Has_Others);
                           end if;
                        end;

                        declare
                           Byt_U : Unbounded_String;
                           EAl   : constant Natural := Elem_Storage_Align (ETI);
                        begin
                           Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt_U, Is_Bit_Packed => TI.Is_Bit_Packed);
                           Emit_Inst (Ctx.E, Byt & " = add.i64 " & To_String (Byt_U) & ", 0");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Byt & ", " & Img (EAl), "ptr", Buf_U);
                           Emit_Init_Composite (Ctx, To_String (Buf_U), ET, Node, Firsts, Lasts, Exact_Bounds => True);
                           Release_Agg_Pass1_Cache (Ctx, Temp_Rng_Keys, Temp_Exp_Keys);
                           Res.Kind          := EK_Slice;
                           Res.Reg           := Buf_U;
                           Res.Pir_Type      := To_Unbounded_String ("ptr");
                           Res.Ada_Type      := ET;
                           Res.Align         := EAl;
                           Res.NDims         := ND;
                           Res.First_Regs    := Firsts;
                           Res.Last_Regs     := Lasts;
                           Res.Is_Bit_Packed := TI.Is_Bit_Packed;
                           return Res;
                        end;
                     end;
                  elsif TI.Kind = TK_Void then
                     declare
                        R : constant String := Next_Reg (Ctx.E, "aggv");
                     begin
                        Emit_Inst (Ctx.E, R & " = const.ptr 0");
                        Res.Kind := EK_Addr; Res.Reg := To_Unbounded_String (R);
                        Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Ada_Type := ET; Res.Align := 1;
                        return Res;
                     end;
                  else
                     declare
                        Tmp : constant String := Next_Reg (Ctx.E, "aggtmp");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (TI.Pir_Type) & ", align " & Img (TI.Align));
                        Emit_Init_Composite (Ctx, Tmp, ET, Node);
                        Res.Kind     := EK_Addr;
                        Res.Reg      := To_Unbounded_String (Tmp);
                        Res.Pir_Type := TI.Pir_Type;
                        Res.Ada_Type := ET;
                        Res.Align    := TI.Align;
                        return Res;
                     end;
                  end if;
               end;
            end;

         when DN_QUALIFIED_ALLOCATOR | DN_SUBTYPE_ALLOCATOR =>
            declare
               ET     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Node));
               Des_T  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, ET));
               Alloc_T : TREE := Des_T;
               Ptr_R  : Unbounded_String;

               -- Resolve master for `new` allocator: prefer the access type's declaring master (LRM 9.4)
               function Resolve_Alloc_Master return Unbounded_String is
                  Cur : TREE := Base_Type_Spec (ET);
               begin
                  for Step in 1 .. 16 loop
                     exit when Is_Void_Tree (Cur) or else KIND (Cur) /= DN_ACCESS;
                     declare
                        T_Key : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (Cur), To_String (Ctx.Gen_Inst_Tag));
                        Use_K : Unsigned_32 := 0;
                     begin
                        if Ctx.Access_Masters.Contains (T_Key) then
                           Use_K := T_Key;
                        elsif Ctx.Access_Masters.Contains (Tree_Key (Cur)) then
                           Use_K := Tree_Key (Cur);
                        end if;
                        if Use_K /= 0 then
                           declare
                              AMI : constant Access_Master_Info := Ctx.Access_Masters.Element (Use_K);
                              MV  : constant String := Next_Reg (Ctx.E, "amv");
                           begin
                              if Length (AMI.Local_Ptr) > 0 then
                                 if AMI.Owner_Subp = Ctx.Cur_Subp_Key then
                                    Emit_Inst (Ctx.E, MV & " = load.ptr " & To_String (AMI.Local_Ptr) & ", align 8");
                                    return To_Unbounded_String (MV);
                                 else
                                    -- P3-4.3: Prefer static-link frame capture over global mirror to avoid concurrent/recursive races
                                    if AMI.Cap_Slot > 0 then
                                       declare
                                          SP : constant String :=
                                            Emit_Captured_Slot_Ptr (Ctx, AMI.Owner_Subp, AMI.Cap_Slot);
                                       begin
                                          if SP /= "0" then
                                             declare
                                                MP : constant String := Next_Reg (Ctx.E, "amp");
                                             begin
                                                Emit_Inst (Ctx.E, MP & " = load.ptr " & SP & ", align 8");
                                                Emit_Inst (Ctx.E, MV & " = load.ptr " & MP & ", align 8");
                                                return To_Unbounded_String (MV);
                                             end;
                                          end if;
                                       end;
                                    end if;
                                    if Length (AMI.Global_Sym) > 0 then
                                       declare
                                          MA : constant String := Next_Reg (Ctx.E, "ama");
                                       begin
                                          Emit_Inst (Ctx.E, MA & " = addr " & To_String (AMI.Global_Sym));
                                          Emit_Inst (Ctx.E, MV & " = load.ptr " & MA & ", align 8");
                                          return To_Unbounded_String (MV);
                                       end;
                                    end if;
                                 end if;
                              elsif Length (AMI.Global_Sym) > 0 then
                                 declare
                                    MA : constant String := Next_Reg (Ctx.E, "ama");
                                 begin
                                    Emit_Inst (Ctx.E, MA & " = addr " & To_String (AMI.Global_Sym));
                                    Emit_Inst (Ctx.E, MV & " = load.ptr " & MA & ", align 8");
                                    return To_Unbounded_String (MV);
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                     Cur := Resolve_Type_Spec (D (SM_DERIVED, Cur));
                  end loop;
                  declare
                     Root_A : TREE := Base_Type_Spec (ET);
                     Src_A  : TREE := CONST_VOID;
                  begin
                     for Step in 1 .. 16 loop
                        exit when Is_Void_Tree (Root_A) or else KIND (Root_A) /= DN_ACCESS;
                        exit when Is_Void_Tree (D (SM_DERIVED, Root_A));
                        Root_A := Resolve_Type_Spec (D (SM_DERIVED, Root_A));
                     end loop;
                     if not Is_Void_Tree (Root_A) and then KIND (Root_A) = DN_ACCESS then
                        Src_A := D (XD_SOURCE_NAME, Root_A);
                     end if;
                     if not Is_Void_Tree (Src_A) and then Is_Library_Level (Src_A) then
                        declare
                           GM : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_global_master", "", "ptr", GM, Nounwind => True);
                           return GM;
                        end;
                     elsif not Is_Void_Tree (Src_A) and then Ctx.In_Subunit
                       and then Type_Contains_Task_AST (D (SM_DESIG_TYPE, Root_A))
                     then
                        -- LRM 9.4(3)(a), 10.2: Access type declared in enclosing unit of a separate subunit
                        declare
                           MSym : constant String := "@ada_accmst__" & Qualified_Ada_Name (Src_A);
                           MA   : constant String := Next_Reg (Ctx.E, "amxs");
                           MV   : constant String := Next_Reg (Ctx.E, "amxv");
                        begin
                           Add_Global_Decl (Ctx.E, MSym, "extern " & MSym & " = global ptr, align 8");
                           Emit_Inst (Ctx.E, MA & " = addr " & MSym);
                           Emit_Inst (Ctx.E, MV & " = load.ptr " & MA & ", align 8");
                           return To_Unbounded_String (MV);
                        end;
                     end if;
                  end;
                  if Length (Ctx.Cur_Master_Reg) > 0 then
                     return Ctx.Cur_Master_Reg;
                  end if;
                  declare
                     GM : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_global_master", "", "ptr", GM, Nounwind => True);
                     return GM;
                  end;
               end Resolve_Alloc_Master;

               procedure Emit_Acc_Alloc (Sz_I64 : String; Out_Ptr : out Unbounded_String; Align : Natural := 16) is
                  PI : constant Storage_Pool_Info := Resolve_Storage_Pool_Info (Ctx, ET);
               begin
                  if PI.Found then
                     declare
                        L64 : constant String := Emit_Load_Storage_Size_I64 (Ctx, PI);
                        UP  : constant String := Emit_Pool_Used_Ptr (Ctx, PI);
                     begin
                        if Align > 16 then
                           Emit_Call_Or_Invoke (Ctx, "@__ada_pool_alloc_aligned",
                             UP & ", " & L64 & ", " & Sz_I64 & ", " & Img (Align), "ptr", Out_Ptr);
                        else
                           Emit_Call_Or_Invoke (Ctx, "@__ada_pool_alloc", UP & ", " & L64 & ", " & Sz_I64, "ptr", Out_Ptr);
                        end if;
                        return;
                     end;
                  end if;
                  if Align > 16 then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Sz_I64 & ", " & Img (Align), "ptr", Out_Ptr);
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Sz_I64, "ptr", Out_Ptr);
                  end if;
               end Emit_Acc_Alloc;

               type Alloc_Master_Guard is record
                  Saved_M : Unbounded_String;
                  Mst_R   : Unbounded_String;
                  Mk_R    : Unbounded_String;
                  L_Fail  : Unbounded_String;
               end record;

               procedure Begin_Alloc_Master_Guard (G : out Alloc_Master_Guard) is
               begin
                  G.Saved_M := Ctx.Cur_Master_Reg;
                  G.Mst_R   := Resolve_Alloc_Master;
                  G.L_Fail  := To_Unbounded_String (Next_Label (Ctx.E, "alcf"));
                  Ctx.Cur_Master_Reg := G.Mst_R;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_master_mark", To_String (G.Mst_R), "ptr", G.Mk_R);
                  Ctx.Handlers.Append ((Handler_Label => G.L_Fail,
                                        Current_Exn   => Null_Unbounded_String,
                                        In_Handler    => False,
                                        SS_Mark       => Null_Unbounded_String,
                                        SP_Mark       => Null_Unbounded_String));
               end Begin_Alloc_Master_Guard;

               procedure End_Alloc_Master_Guard (G : Alloc_Master_Guard) is
                  L_Done : constant String := Next_Label (Ctx.E, "alcd");
                  Ex_R   : constant String := Next_Reg (Ctx.E, "alce");
                  Dummy  : Unbounded_String;
               begin
                  Ctx.Handlers.Delete_Last;
                  Ctx.Cur_Master_Reg := G.Saved_M;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate_since",
                    To_String (G.Mst_R) & ", " & To_String (G.Mk_R), "", Dummy);
                  Emit_Term (Ctx.E, "jmp " & L_Done);
                  Emit_Label (Ctx.E, To_String (G.L_Fail), Ex_R & ": ptr");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_master_abort_since",
                    To_String (G.Mst_R) & ", " & To_String (G.Mk_R), "", Dummy, Nounwind => True);
                  Emit_Raise_Reg (Ctx, Ex_R);
                  Emit_Label (Ctx.E, L_Done);
               end End_Alloc_Master_Guard;
            begin
               if K = DN_SUBTYPE_ALLOCATOR then
                  declare
                     SI_A           : constant TREE := D (AS_SUBTYPE_INDICATION, Node);
                     Has_Inline_Con : constant Boolean :=
                       not Is_Void_Tree (SI_A) and then KIND (SI_A) = DN_SUBTYPE_INDICATION
                       and then not Is_Void_Tree (D (AS_CONSTRAINT, SI_A));
                     ST             : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Node));
                  begin
                     if not Is_Void_Tree (ST) then
                        Alloc_T := ST;
                        if Ctx.Enable_Checks and then Has_Inline_Con
                          and then KIND (ST) in DN_CONSTRAINED_ACCESS | DN_CONSTRAINED_RECORD
                        then
                           Emit_Type_Elab_Checks (Ctx, ST);
                        end if;
                     end if;
                  end;
               elsif K = DN_QUALIFIED_ALLOCATOR then
                  declare
                     Q  : constant TREE := D (AS_QUALIFIED, Node);
                     QT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Q));
                  begin
                     if not Is_Void_Tree (QT) then
                        Alloc_T := QT;
                     end if;
                  end;
               end if;

               -- Access-to-unconstrained-array allocator: heap-allocate data + @__ada_arr_desc!
               if Is_Access_To_Uncon_Array (Ctx, ET) then
                  declare
                     Base_Arr : constant TREE := Resolve_Type_Spec (Base_Type_Spec (Des_T));
                     BTI      : constant Type_Info := Get_Type_Info (Ctx, Base_Arr);
                     ETI      : constant Type_Info := Get_Type_Info (Ctx, BTI.Elem_Type);
                     EAl      : constant Natural := Elem_Storage_Align (ETI);
                     ESz      : constant Natural := Elem_Storage_Size (ETI);
                     Firsts   : Str_Array_4;
                     Lasts    : Str_Array_4;
                     ND       : Natural := 0;
                     Data_Ptr : Unbounded_String;
                     Desc_Ptr : Unbounded_String;
                  begin
                     if K = DN_QUALIFIED_ALLOCATOR then
                        declare
                           Q      : constant TREE := D (AS_QUALIFIED, Node);
                           -- P3-3.6 & P3-3.15: Evaluate Q (not D(AS_EXP, Q)) so Qual_T bounds/checks run BEFORE Emit_Acc_Alloc!
                           Src    : constant Expr_Val := Emit_Expr (Ctx, Q, Alloc_T);
                           Tot64  : Unbounded_String;
                           Byt    : Unbounded_String;
                        begin
                           ND := Natural'Max (1, Natural'Min ((if Src.NDims > 0 then Src.NDims else Natural'Max (1, BTI.NDims)), Max_Array_Dims));
                           for D_Idx in 1 .. ND loop
                              Get_Array_Dim_Bounds (Ctx, Src, D_Idx, Firsts (D_Idx), Lasts (D_Idx));
                           end loop;
                           -- P3-3.15: Check base & designated bounds BEFORE charging storage pool via Emit_Acc_Alloc!
                           if Ctx.Enable_Checks then
                              for D_Idx in 1 .. Natural'Min (ND, BTI.NDims) loop
                                 if not Is_Void_Tree (BTI.Dims (D_Idx).Idx_Type) then
                                    Emit_Non_Null_Index_Check (Ctx, To_String (Firsts (D_Idx)), To_String (Lasts (D_Idx)), BTI.Dims (D_Idx).Idx_Type);
                                 end if;
                              end loop;
                              if not Is_Void_Tree (Des_T) and then KIND (Des_T) = DN_CONSTRAINED_ARRAY then
                                 declare
                                    DesTI  : constant Type_Info := Get_Type_Info (Ctx, Des_T);
                                    DF, DL : Str_Array_4;
                                    ND_D   : constant Natural := Natural'Min (ND, DesTI.NDims);
                                 begin
                                    for D_Idx in 1 .. ND_D loop
                                       Emit_Index_Bounds (Ctx, DesTI.Dims (D_Idx).Idx_Type, DF (D_Idx), DL (D_Idx));
                                    end loop;
                                    Emit_Exact_Bounds_Check (Ctx, Firsts, Lasts, DF, DL, ND_D);
                                 end;
                              end if;
                           end if;
                           Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt, Is_Bit_Packed => BTI.Is_Bit_Packed);
                           Emit_Acc_Alloc (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "qa"), Data_Ptr);
                           Emit_Copy_Composite (Ctx, To_String (Data_Ptr), Src, Base_Arr);
                        end;
                     else
                        -- DN_SUBTYPE_ALLOCATOR for array: evaluate bounds from Alloc_T's SM_INDEX_SUBTYPE_S
                        declare
                           Sub_S : constant TREE :=
                             (if not Is_Void_Tree (Alloc_T) and then KIND (Alloc_T) = DN_CONSTRAINED_ARRAY
                              then D (SM_INDEX_SUBTYPE_S, Alloc_T) else CONST_VOID);
                           Tot64 : Unbounded_String;
                           Byt   : Unbounded_String;
                        begin
                           if not Is_Void_Tree (Sub_S) then
                              declare
                                 IL    : SEQ_TYPE := LIST (Sub_S);
                                 Idx_T : TREE;
                              begin
                                 while not IS_EMPTY (IL) and then ND < Max_Array_Dims loop
                                    POP (IL, Idx_T);
                                    ND := ND + 1;
                                    declare
                                       F64, L64 : Unbounded_String;
                                    begin
                                       Emit_Index_Bounds (Ctx, Subst_Tree (Ctx, Idx_T), F64, L64);
                                       -- LRM 4.8(7) & 3.6.1: check non-null index bounds against array index subtype BEFORE allocating/activating!
                                       if Ctx.Enable_Checks and then ND <= BTI.NDims and then not Is_Void_Tree (BTI.Dims (ND).Idx_Type) then
                                          Emit_Non_Null_Index_Check (Ctx, To_String (F64), To_String (L64), BTI.Dims (ND).Idx_Type);
                                       end if;
                                       Firsts (ND) := F64;
                                       Lasts (ND)  := L64;
                                    end;
                                 end loop;
                              end;
                           end if;
                           if ND = 0 then
                              ND := 1;
                              Firsts (1) := To_Unbounded_String ("1");
                              Lasts (1)  := To_Unbounded_String ("0");
                           end if;
                           -- P3-4.7: Check designated subtype bounds BEFORE heap allocation & task creation/activation!
                           if Ctx.Enable_Checks and then not Is_Void_Tree (Des_T) and then KIND (Des_T) = DN_CONSTRAINED_ARRAY then
                              declare
                                 DesTI  : constant Type_Info := Get_Type_Info (Ctx, Des_T);
                                 DF, DL : Str_Array_4;
                                 ND_D   : constant Natural := Natural'Min (ND, DesTI.NDims);
                              begin
                                 for D_Idx in 1 .. ND_D loop
                                    Emit_Index_Bounds (Ctx, DesTI.Dims (D_Idx).Idx_Type, DF (D_Idx), DL (D_Idx));
                                 end loop;
                                 Emit_Exact_Bounds_Check (Ctx, Firsts, Lasts, DF, DL, ND_D);
                              end;
                           end if;
                           Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt, Is_Bit_Packed => BTI.Is_Bit_Packed);
                           Emit_Acc_Alloc (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "sa"), Data_Ptr);
                           -- Default-initialize & activate elements for unconstrained array of tasks/records/access/arrays (c85006e!)
                           if Elem_Needs_Default_Init (Ctx, BTI.Elem_Type, ETI) then
                              declare
                                 G : Alloc_Master_Guard;
                              begin
                                 Begin_Alloc_Master_Guard (G);
                                 Emit_Default_Init_Array_Loop (Ctx, To_String (Data_Ptr), To_String (Tot64), BTI.Elem_Type, ETI);
                                 End_Alloc_Master_Guard (G);
                              end;
                           end if;
                        end;
                     end if;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Img (Arr_Desc_Size), "ptr", Desc_Ptr);
                     Emit_Store_Arr_Desc (Ctx, To_String (Desc_Ptr), To_String (Data_Ptr), Firsts, Lasts, ND);
                     if Is_Void_Tree (Des_T) or else KIND (Des_T) /= DN_CONSTRAINED_ARRAY then
                        Emit_Discriminant_Check (Ctx, To_String (Desc_Ptr), ET, Is_Access => True);
                     end if;
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := Desc_Ptr;
                     Res.Pir_Type := To_Unbounded_String ("ptr");
                     Res.Ada_Type := ET;
                     Res.Align    := 8;
                     return Res;
                  end;
               end if;

               declare
                  DTI : constant Type_Info := Get_Type_Info (Ctx, Alloc_T);
                  -- Helper: check exact bounds of an allocated constrained array against Des_T (c48007c, c48009d/e/h)
                  procedure Check_Alloc_Arr_Des_Bounds (AF, AL : Str_Array_4; ND_A : Natural) is
                  begin
                     if Ctx.Enable_Checks and then not Is_Void_Tree (Des_T) and then KIND (Des_T) = DN_CONSTRAINED_ARRAY then
                        declare
                           DesTI  : constant Type_Info := Get_Type_Info (Ctx, Des_T);
                           DF, DL : Str_Array_4;
                           ND_D   : constant Natural := Natural'Min (ND_A, DesTI.NDims);
                        begin
                           for D_I in 1 .. ND_D loop
                              Emit_Index_Bounds (Ctx, DesTI.Dims (D_I).Idx_Type, DF (D_I), DL (D_I));
                           end loop;
                           Emit_Exact_Bounds_Check (Ctx, AF, AL, DF, DL, ND_D);
                        end;
                     end if;
                  end Check_Alloc_Arr_Des_Bounds;
               begin
                  if (K = DN_SUBTYPE_ALLOCATOR or else K = DN_QUALIFIED_ALLOCATOR)
                    and then DTI.Kind = TK_Constrained_Array
                    and then DTI.Is_Dynamic
                  then
                     -- Dynamic constrained array allocator (`new ARR` or `new ARR'(...)` where ARR has dynamic bounds)
                     declare
                        ETI    : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
                        EAl    : constant Natural := Elem_Storage_Align (ETI);
                        ESz    : constant Natural := Elem_Storage_Size (ETI);
                        ND     : constant Natural := Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims));
                        Firsts : Str_Array_4;
                        Lasts  : Str_Array_4;
                        Tot64  : Unbounded_String;
                        Byt    : Unbounded_String;
                        AlB    : Unbounded_String;
                     begin
                        for D_I in 1 .. ND loop
                           Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, Firsts (D_I), Lasts (D_I));
                        end loop;
                        Check_Alloc_Arr_Des_Bounds (Firsts, Lasts, ND);
                        Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt, Is_Bit_Packed => DTI.Is_Bit_Packed);
                        AlB := To_Unbounded_String (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "da"));
                        if K = DN_QUALIFIED_ALLOCATOR then
                           -- P3-3.15: Initialize & check qualified expr into temp SS buffer BEFORE charging pool via Emit_Acc_Alloc!
                           declare
                              Q      : constant TREE := D (AS_QUALIFIED, Node);
                              Init_E : constant TREE := D (AS_EXP, Q);
                              Tmp_B  : Unbounded_String;
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (AlB) & ", " & Img (EAl), "ptr", Tmp_B);
                              Emit_Init_Composite (Ctx, To_String (Tmp_B), Alloc_T, Init_E,
                                Dst_Firsts => Firsts, Dst_Lasts => Lasts, Exact_Bounds => True);
                              Emit_Acc_Alloc (To_String (AlB), Ptr_R);
                              Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr_R) & ", " & To_String (Tmp_B) & ", " & To_String (AlB) & ", align " & Img (EAl));
                           end;
                        elsif Elem_Needs_Default_Init (Ctx, DTI.Elem_Type, ETI) then
                           declare
                              G : Alloc_Master_Guard;
                           begin
                              Emit_Acc_Alloc (To_String (AlB), Ptr_R, Align => EAl);
                              Begin_Alloc_Master_Guard (G);
                              Emit_Default_Init_Array_Loop (Ctx, To_String (Ptr_R), To_String (Tot64), DTI.Elem_Type, ETI);
                              End_Alloc_Master_Guard (G);
                           end;
                        else
                           Emit_Acc_Alloc (To_String (AlB), Ptr_R, Align => EAl);
                        end if;
                     end;
                  else
                  if DTI.Kind = TK_Constrained_Array then
                     declare
                        ND_S : constant Natural := Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims));
                        AF, AL : Str_Array_4;
                     begin
                        for D_I in 1 .. ND_S loop
                           Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, AF (D_I), AL (D_I));
                        end loop;
                        Check_Alloc_Arr_Des_Bounds (AF, AL, ND_S);
                     end;
                  end if;
                  if K = DN_QUALIFIED_ALLOCATOR and then DTI.Kind = TK_Unconstrained_Array then
                     declare
                        Q      : constant TREE := D (AS_QUALIFIED, Node);
                        Init_E : constant TREE := D (AS_EXP, Q);
                        Src    : constant Expr_Val := Emit_Expr (Ctx, Init_E, Alloc_T);
                        ND_U   : constant Natural := Natural'Max (1, Natural'Min ((if Src.NDims > 0 then Src.NDims else DTI.NDims), Max_Array_Dims));
                        AF, AL : Str_Array_4;
                        DesTI  : constant Type_Info := Get_Type_Info (Ctx, Des_T);
                     begin
                        for D_I in 1 .. ND_U loop
                           Get_Array_Dim_Bounds (Ctx, Src, D_I, AF (D_I), AL (D_I));
                        end loop;
                        Check_Alloc_Arr_Des_Bounds (AF, AL, ND_U);
                        if DesTI.Kind = TK_Constrained_Array and then DesTI.Is_Dynamic then
                           declare
                              ETI_D : constant Type_Info := Get_Type_Info (Ctx, DesTI.Elem_Type);
                              EAl_D : constant Natural := Elem_Storage_Align (ETI_D);
                              ESz_D : constant Natural := Elem_Storage_Size (ETI_D);
                              Tot_D, Byt_D : Unbounded_String;
                           begin
                              Emit_Array_Byte_Size_I64 (Ctx, AF, AL, ND_U, ESz_D, Tot_D, Byt_D, Is_Bit_Packed => DesTI.Is_Bit_Packed);
                              Emit_Acc_Alloc (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt_D), EAl_D, "qa2"), Ptr_R, Align => EAl_D);
                           end;
                        else
                           Emit_Acc_Alloc (Img (Natural'Max (1, DesTI.Byte_Size)), Ptr_R, Align => DesTI.Align);
                        end if;
                        Emit_Copy_Composite (Ctx, To_String (Ptr_R), Src, Des_T);
                     end;
                  else
                  if K = DN_QUALIFIED_ALLOCATOR then
                     -- P3-3.15: Evaluate qualified expr & check constraints BEFORE charging storage pool via Emit_Acc_Alloc!
                     declare
                        Q : constant TREE := D (AS_QUALIFIED, Node);
                        Init_E : constant TREE := D (AS_EXP, Q);
                     begin
                        if DTI.Kind = TK_Scalar then
                           declare
                              V  : constant Expr_Val := Emit_Expr (Ctx, Init_E, Alloc_T);
                              VP : constant String := To_String (V.Pir_Type);
                              DP : constant String := To_String (DTI.Pir_Type);
                              VR : constant String :=
                                Emit_Typed_Scalar_Convert (Ctx, To_String (V.Reg), V.Ada_Type, VP, Alloc_T, DP, Check_Range => True);
                           begin
                              if Des_T /= Alloc_T then
                                 Emit_Range_Check (Ctx, VR, DP, Des_T);
                              end if;
                              Emit_Discriminant_Check (Ctx, VR, Alloc_T, Is_Access => True);
                              Emit_Discriminant_Check (Ctx, VR, Des_T, Is_Access => True);
                              Emit_Acc_Alloc (Img (Natural'Max (1, DTI.Byte_Size)), Ptr_R);
                              declare
                                 MVR : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, DP, Alloc_T);
                              begin
                                 Emit_Inst (Ctx.E,
                                   "store." & DP & " " & MVR &
                                   ", " & To_String (Ptr_R) & ", align " & Img (DTI.Align));
                              end;
                           end;
                        else
                           declare
                              Sz_B   : constant Natural := Natural'Max (1, DTI.Byte_Size);
                              Al_B   : constant Natural := Natural'Max (1, DTI.Align);
                              Big_Q  : constant Boolean := Sz_B > 4096;
                              Tmp_P  : Unbounded_String;
                              SS_Mk  : Unbounded_String;
                           begin
                              if Big_Q then
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", SS_Mk);
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Img (Sz_B) & ", " & Img (Al_B), "ptr", Tmp_P);
                              else
                                 declare
                                    TR : constant String := Next_Reg (Ctx.E, "qat");
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, TR & " = alloca [" & Img (Sz_B) & " x i8], align " & Img (Al_B));
                                    Tmp_P := To_Unbounded_String (TR);
                                 end;
                              end if;
                              Emit_Init_Composite (Ctx, To_String (Tmp_P), Alloc_T, Init_E, Exact_Bounds => True);
                              Emit_Discriminant_Check (Ctx, To_String (Tmp_P), Alloc_T);
                              Emit_Discriminant_Check (Ctx, To_String (Tmp_P), Des_T);
                              Emit_Acc_Alloc (Img (Sz_B), Ptr_R, Align => Al_B);
                              Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr_R) & ", " & To_String (Tmp_P) & ", " & Img (Sz_B) & ", align " & Img (Al_B));
                              if Big_Q then
                                 Emit_Inst (Ctx.E, "call @__ada_ss_release(" & To_String (SS_Mk) & ")");
                              end if;
                           end;
                        end if;
                     end;
                  else
                     -- Subtype allocator (`new T`): initialize & check constraints BEFORE charging storage pool (P5-2 #5d),
                     -- then activate newly created tasks; if init/alloc raises, abort unactivated tasks (LRM 9.3(4-5))!
                     if Is_Task_Type (Alloc_T) then
                        declare
                           G  : Alloc_Master_Guard;
                           TH : Unbounded_String;
                        begin
                           Begin_Alloc_Master_Guard (G);
                           TH := To_Unbounded_String (Emit_Create_Task_Handle (Ctx, Alloc_T, Activate_Now => False));
                           Emit_Acc_Alloc (Img (Natural'Max (1, DTI.Byte_Size)), Ptr_R);
                           Emit_Inst (Ctx.E, "store.ptr " & To_String (TH) & ", " & To_String (Ptr_R) & ", align 8");
                           End_Alloc_Master_Guard (G);
                        end;
                     else
                        declare
                           G       : Alloc_Master_Guard;
                           Sz_S    : constant Natural := Natural'Max (1, DTI.Byte_Size);
                           Al_S    : constant Natural := Natural'Max (1, DTI.Align);
                           Use_Tmp : constant Boolean := DTI.Kind = TK_Record;
                           Use_SS  : constant Boolean := Use_Tmp and then Sz_S > 4096;
                           Init_P  : Unbounded_String;
                           SS_Mk   : Unbounded_String;
                        begin
                           if Use_SS then
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", SS_Mk);
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Img (Sz_S) & ", " & Img (Al_S), "ptr", Init_P);
                           elsif Use_Tmp then
                              declare
                                 Tmp_S : constant String := Next_Reg (Ctx.E, "salct");
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Tmp_S & " = alloca [" & Img (Sz_S) & " x i8], align " & Img (Al_S));
                                 Init_P := To_Unbounded_String (Tmp_S);
                              end;
                           else
                              Emit_Acc_Alloc (Img (Sz_S), Ptr_R, Align => Al_S);
                              Init_P := Ptr_R;
                           end if;
                           Begin_Alloc_Master_Guard (G);
                           Emit_Default_Init (Ctx, To_String (Init_P), Alloc_T, Activate_Tasks => False);
                           Emit_Discriminant_Check (Ctx, To_String (Init_P), ET, Is_Access => True);
                           if Use_Tmp then
                              Emit_Acc_Alloc (Img (Sz_S), Ptr_R, Align => Al_S);
                              Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr_R) & ", " & To_String (Init_P) & ", " & Img (Sz_S) & ", align " & Img (Al_S));
                              if Use_SS then
                                 Emit_Inst (Ctx.E, "call @__ada_ss_release(" & To_String (SS_Mk) & ")");
                              end if;
                           end if;
                           End_Alloc_Master_Guard (G);
                        end;
                     end if;
                  end if;
                  end if;
                  end if;
               end;
               Res.Kind     := EK_Scalar;
               Res.Reg      := Ptr_R;
               Res.Pir_Type := To_Unbounded_String ("ptr");
               Res.Ada_Type := ET;
               Res.Align    := 8;
               return Res;
            end;

         when DN_USED_NAME_ID =>
            -- Inside a task body, the task type name denotes the currently executing task (LRM 9.1(7))
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Node)));
               TS  : TREE := CONST_VOID;
            begin
               if not Is_Void_Tree (Def) then
                  if KIND (Def) in CLASS_TYPE_NAME | DN_TASK_BODY_ID then
                     TS := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Def));
                  elsif KIND (Def) = DN_VARIABLE_ID then
                     TS := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                  end if;
               end if;
               if Is_Task_Type (TS) then
                  declare
                     Self_R : constant String := Emit_Enclosing_Task_Self_By_Key (Ctx, Tree_Key (TS));
                  begin
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Self_R);
                     Res.Pir_Type := To_Unbounded_String ("ptr");
                     Res.Ada_Type := TS;
                     Res.Align    := 8;
                     return Res;
                  end;
               end if;
               declare
                  R : constant String := Next_Reg (Ctx.E, "unk");
               begin
                  Emit_Inst (Ctx.E, R & " = const.i32 0");
                  Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
                  Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  return Res;
               end;
            end;

         when others =>
            declare
               R : constant String := Next_Reg (Ctx.E, "unk");
            begin
               Emit_Comment (Ctx.E, "Unhandled expr node: " & NODE_IMAGE (K));
               Emit_Inst (Ctx.E, R & " = const.i32 0");
               Res.Kind := EK_Scalar; Res.Reg := To_Unbounded_String (R);
               Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
               return Res;
            end;
      end case;
   end Emit_Expr;

   function Emit_Typed_Scalar_Convert
     (Ctx         : in out Context;
      Val_Reg     : String;
      Src_Type    : TREE;
      Src_Pir     : String;
      Dst_Type    : TREE;
      Dst_Pir     : String;
      Check_Range : Boolean := False) return String
   is
      ST : constant TREE := Subst_Resolve_Type (Ctx, Src_Type);
      DT : constant TREE := Subst_Resolve_Type (Ctx, Dst_Type);
      Src_Is_FP : constant Boolean := Src_Pir = "f64" or else Src_Pir = "f32";
   begin
      if not Is_Void_Tree (DT) then
         declare
            Chk        : constant String := (if Ctx.Enable_Checks then "1" else "0");
            UnsD       : constant Boolean := Is_Unsigned_Scalar (DT, Dst_Pir);
            MinB, MaxB : Long_Long_Integer;

            function Round_F64_To_Dst (F64_Reg : String) return String is
               V64 : Unbounded_String;
               R   : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_to_i64_round",
                 F64_Reg & ", " & Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
               R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", Dst_Pir));
               if Check_Range then
                  Emit_Range_Check (Ctx, To_String (R), Dst_Pir, DT);
               end if;
               return To_String (R);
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
                  if Ctx.Enable_Checks then
                     declare
                        FMax : constant String := Emit_Float_Const_Safe (Ctx, 3.4028234663852886E+38, "f64", "f32mx");
                        FMin : constant String := Emit_Float_Const_Safe (Ctx, -3.4028234663852886E+38, "f64", "f32mn");
                        GtMx : constant String := Next_Reg (Ctx.E, "f32gt");
                        LtMn : constant String := Next_Reg (Ctx.E, "f32lt");
                        Ovf  : constant String := Next_Reg (Ctx.E, "f32ov");
                     begin
                        Emit_Inst (Ctx.E, GtMx & " = fcmp_ugt.f64 " & Val_Reg & ", " & FMax);
                        Emit_Inst (Ctx.E, LtMn & " = fcmp_ult.f64 " & Val_Reg & ", " & FMin);
                        Emit_Inst (Ctx.E, Ovf & " = or.i8 " & GtMx & ", " & LtMn);
                        Emit_Check_Fail_If (Ctx, Ovf);
                     end;
                  end if;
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
                     if Ctx.Enable_Checks then
                        declare
                           FMax : constant String := Emit_Float_Const_Safe (Ctx, 3.4028234663852886E+38, "f64", "xf32mx");
                           FMin : constant String := Emit_Float_Const_Safe (Ctx, -3.4028234663852886E+38, "f64", "xf32mn");
                           GtMx : constant String := Next_Reg (Ctx.E, "xf32gt");
                           LtMn : constant String := Next_Reg (Ctx.E, "xf32lt");
                           Ovf  : constant String := Next_Reg (Ctx.E, "xf32ov");
                        begin
                           Emit_Inst (Ctx.E, GtMx & " = fcmp_ugt.f64 " & Sc & ", " & FMax);
                           Emit_Inst (Ctx.E, LtMn & " = fcmp_ult.f64 " & Sc & ", " & FMin);
                           Emit_Inst (Ctx.E, Ovf & " = or.i8 " & GtMx & ", " & LtMn);
                           Emit_Check_Fail_If (Ctx, Ovf);
                        end;
                     end if;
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
                  OkS, OkD : Boolean;
                  NS, DS, ND, DD : Integer_64;
               begin
                  Fixed_Small_Rational (ST, OkS, NS, DS);
                  Fixed_Small_Rational (DT, OkD, ND, DD);
                  if OkS and then OkD then
                     declare
                        F1 : Unsigned_64 := Unsigned_64 (NS);
                        F2 : Unsigned_64 := Unsigned_64 (DD);
                        G1 : Unsigned_64 := Unsigned_64 (DS);
                        G2 : Unsigned_64 := Unsigned_64 (ND);
                        procedure Cancel (X, Y : in out Unsigned_64) is
                           A : Unsigned_64 := X; B : Unsigned_64 := Y; T : Unsigned_64;
                        begin
                           while B /= 0 loop T := A mod B; A := B; B := T; end loop;
                           if A > 1 then X := X / A; Y := Y / A; end if;
                        end Cancel;
                     begin
                        Cancel (F1, G1); Cancel (F1, G2);
                        Cancel (F2, G1); Cancel (F2, G2);
                        if not (F1 = 1 and then F2 = 1 and then G1 = 1 and then G2 = 1) then
                           declare
                              V64_In : constant String := Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, "i64");
                              V64    : Unbounded_String;
                              R      : Unbounded_String;
                           begin
                              if F1 <= Unsigned_64 (Integer_64'Last) / F2
                                and then G1 <= Unsigned_64 (Integer_64'Last) / G2
                              then
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mul_i64",
                                   V64_In & ", 1, " &
                                   Img (Long_Long_Integer (F1 * F2)) & ", " & Img (Long_Long_Integer (G1 * G2)) & ", " &
                                   Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                              else
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mul_rat_i64",
                                   V64_In & ", 1, " &
                                   Img (Long_Long_Integer (F1)) & ", " & Img (Long_Long_Integer (F2)) & ", " &
                                   Img (Long_Long_Integer (G1)) & ", " & Img (Long_Long_Integer (G2)) & ", " &
                                   Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                              end if;
                              R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", Dst_Pir));
                              if Check_Range then
                                 Emit_Range_Check (Ctx, To_String (R), Dst_Pir, DT);
                              end if;
                              return To_String (R);
                           end;
                        end if;
                     end;
                  else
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
                  ND, DD : Integer_64;
               begin
                  Fixed_Small_Rational (DT, OkD, ND, DD);
                  if OkD then
                     declare
                        V64_In : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, ST);
                        V64    : Unbounded_String;
                        R      : Unbounded_String;
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mul_i64",
                          V64_In & ", 1, " &
                          Img (Long_Long_Integer (DD)) & ", " & Img (Long_Long_Integer (ND)) & ", " &
                          Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                        R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", Dst_Pir));
                        if Check_Range then
                           Emit_Range_Check (Ctx, To_String (R), Dst_Pir, DT);
                        end if;
                        return To_String (R);
                     end;
                  else
                     declare
                        Fl : constant String := Next_Reg (Ctx.E, "i2xf");
                        Sc : constant String := Next_Reg (Ctx.E, "i2xs");
                        Op : constant String := (if Is_Unsigned_Scalar (ST, Src_Pir) then "uitofp.f64 " else "sitofp.f64 ");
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
                  NS, DS : Integer_64;
               begin
                  Fixed_Small_Rational (ST, OkS, NS, DS);
                  if OkS then
                     declare
                        V64_In : constant String := Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, "i64");
                        V64    : Unbounded_String;
                        R      : Unbounded_String;
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_fixed_mul_i64",
                          V64_In & ", 1, " &
                          Img (Long_Long_Integer (NS)) & ", " & Img (Long_Long_Integer (DS)) & ", " &
                          Img (MinB) & ", " & Img (MaxB) & ", " & Chk, "i64", V64);
                        R := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V64), "i64", Dst_Pir));
                        if Check_Range then
                           Emit_Range_Check (Ctx, To_String (R), Dst_Pir, DT);
                        end if;
                        return To_String (R);
                     end;
                  else
                     return Round_F64_To_Dst (Emit_Fixed_Ticks_To_F64 (Ctx, Val_Reg, ST, "x2i"));
                  end if;
               end;
            elsif Is_Float_Type (DT) and then not Src_Is_FP and then not Is_Void_Tree (ST) and then Is_Discrete_Type (ST) then
               declare
                  R  : constant String := Next_Reg (Ctx.E, "i2f");
                  Op : constant String := (if Is_Unsigned_Scalar (ST, Src_Pir) then "uitofp." else "sitofp.");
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
      begin
         if Ctx.Enable_Checks and then not Is_Void_Tree (DT) then
            if (Src_U /= Dst_U or else (Src_U and then SBits > DBits))
              and then SBits > 0 and then SBits < 64 and then DBits > 0
              and then (Is_Discrete_Type (DT) or else Is_Fixed_Type (DT))
            then
               declare
                  W64 : constant String := Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, "i64", Is_Unsigned => Src_U);
               begin
                  Emit_Range_Check (Ctx, W64, "i64", DT);
                  return Emit_Int_Convert (Ctx, W64, "i64", Dst_Pir);
               end;
            elsif Src_Pir /= "ptr" and then SBits > DBits and then DBits > 0
              and then (Is_Discrete_Type (DT) or else Is_Fixed_Type (DT))
            then
               Emit_Range_Check (Ctx, Val_Reg, Src_Pir, DT);
               Checked_Pre := True;
            elsif Src_Pir = "f64" and then Dst_Pir = "f32" and then Is_Float_Type (DT) then
               -- LRM 4.6(6): Check f32 overflow BEFORE fptrunc.f32, then check DT subtype range AFTER fptrunc.f32!
               declare
                  FMax : constant String := Emit_Float_Const_Safe (Ctx, 3.4028234663852886E+38, "f64", "f32mx");
                  FMin : constant String := Emit_Float_Const_Safe (Ctx, -3.4028234663852886E+38, "f64", "f32mn");
                  GtMx : constant String := Next_Reg (Ctx.E, "f32gt");
                  LtMn : constant String := Next_Reg (Ctx.E, "f32lt");
                  Ovf  : constant String := Next_Reg (Ctx.E, "f32ov");
               begin
                  Emit_Inst (Ctx.E, GtMx & " = fcmp_ugt.f64 " & Val_Reg & ", " & FMax);
                  Emit_Inst (Ctx.E, LtMn & " = fcmp_ult.f64 " & Val_Reg & ", " & FMin);
                  Emit_Inst (Ctx.E, Ovf & " = or.i8 " & GtMx & ", " & LtMn);
                  Emit_Check_Fail_If (Ctx, Ovf);
               end;
            end if;
         end if;
         declare
            Res_R : constant String := Emit_Scalar_Coerce (Ctx, Val_Reg, Src_Pir, Dst_Pir, Is_Unsigned => Src_U);
         begin
            if Check_Range and then not Checked_Pre and then not Is_Void_Tree (DT) then
               Emit_Range_Check (Ctx, Res_R, Dst_Pir, DT);
            end if;
            return Res_R;
         end;
      end;
   end Emit_Typed_Scalar_Convert;

   procedure Emit_Type_Elab_Checks
     (Ctx                 : in out Context;
      T                   : TREE;
      Depth               : Natural := 0;
      Save_Allowed        : Boolean := True;
      Mark_Type           : TREE := CONST_VOID;
      Has_Real_Constraint : Boolean := False)
   is
      R : constant TREE := Subst_Resolve_Type (Ctx, T);
      Was_Active : Boolean := False;
   begin
      if Is_Void_Tree (R) or else Depth > 8 then
         return;
      end if;
      Was_Active := Ctx.Elab_Active_Types.Contains (Tree_Key (R));
      Ctx.Elab_Active_Types.Include (Tree_Key (R));
      begin
      case KIND (R) is
         when DN_CONSTRAINED_RECORD =>
            declare
               BT : constant TREE := Subst_Base_Type (Ctx, R);
               DS : constant TREE :=
                 (if not Is_Void_Tree (BT)
                    and then (KIND (BT) = DN_RECORD or else KIND (BT) = DN_PRIVATE or else KIND (BT) = DN_L_PRIVATE)
                  then D (SM_DISCRIMINANT_S, BT) else CONST_VOID);
               CS          : constant TREE := D (SM_NORMALIZED_DSCRMT_S, R);
               Bound_Discs : Temp_Var_Scope;
               SD          : Saved_Disc_Info;
               Disc_Ada_Ts : Tree_Arr_8 := (others => CONST_VOID);
               Disc_Names  : Str_Array_4;
               Disc_Keys   : array (1 .. 8) of Unsigned_32 := (others => 0);
               D_Idx : Natural := 0;
            begin
               pragma Unreferenced (Disc_Names);
               if not Is_Void_Tree (DS) and then not Is_Void_Tree (CS) then
                  declare
                     DL : SEQ_TYPE := LIST (DS);
                     CL : SEQ_TYPE := LIST (CS);
                     DItem, CItem : TREE;
                  begin
                     while not IS_EMPTY (DL) and then not IS_EMPTY (CL) loop
                        POP (DL, DItem);
                        if KIND (DItem) = DN_DSCRMT_DECL then
                           declare
                              NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DItem));
                              DID : TREE;
                           begin
                              while not IS_EMPTY (NS) and then not IS_EMPTY (CL) loop
                                 POP (NS, DID);
                                 POP (CL, CItem);
                                 D_Idx := D_Idx + 1;
                                 declare
                                    DT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DID));
                                    DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
                                    EV  : constant Expr_Val := Emit_Expr (Ctx, CItem, DT);
                                    VR  : constant String :=
                                      Emit_Typed_Scalar_Convert (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                                        DT, To_String (DTI.Pir_Type), Check_Range => True);
                                    DK  : constant Unsigned_32 := Tree_Key (Canonical_Def (DID));
                                    DV  : Var_Info;
                                    SP  : Unbounded_String;
                                    SG  : Boolean;
                                 begin
                                    if D_Idx <= 8 then
                                       Disc_Ada_Ts (D_Idx) := DT;
                                       Disc_Keys (D_Idx) := DK;
                                    end if;
                                    if D_Idx <= 8 and then Save_Allowed then
                                       Save_Scalar_Slot (Ctx, VR, To_String (DTI.Pir_Type), DTI.Align, SP, SG);
                                       SD.Count := D_Idx;
                                       SD.Ptrs (D_Idx) := SP;
                                       SD.Pir_Types (D_Idx) := DTI.Pir_Type;
                                       SD.Aligns (D_Idx) := DTI.Align;
                                       SD.Is_Global := SG;
                                       SD.Owner_Subp := Ctx.Cur_Subp_Key;
                                    end if;
                                    DV.Kind       := VK_Param_Val;
                                    DV.Pir_Name   := To_Unbounded_String (VR);
                                    DV.Pir_Type   := DTI.Pir_Type;
                                    DV.Ada_Type   := DT;
                                    DV.Align      := DTI.Align;
                                    DV.Owner_Subp := Ctx.Cur_Subp_Key;
                                    Bind_Temp_Var (Ctx, Bound_Discs, DK, DV);
                                 end;
                              end loop;
                           end;
                        end if;
                     end loop;
                  end;
                  if SD.Count > 0 and then Save_Allowed then
                     declare
                        RK_Tag : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (R), To_String (Ctx.Gen_Inst_Tag));
                        Cap_K  : Unsigned_32 := RK_Tag;
                     begin
                        -- Export deterministic global [8 x i64] for cross-CU library named constrained record subtypes
                        if SD.Is_Global and then Is_Named_Subtype_Node (Ctx, R) and then Has_Dynamic_Rec_Discs (Ctx, R) then
                           declare
                              SN_R : constant TREE := D (XD_SOURCE_NAME, R);
                           begin
                              if Is_Library_Level (SN_R) and then not Is_Predefined_Region_Name (SN_R) then
                                 declare
                                    Sym : constant String := "@ada_sd__" & Qualified_Ada_Name (SN_R);
                                    GA  : constant String := Next_Reg (Ctx.E, "sdga");
                                 begin
                                    Add_Global_Decl (Ctx.E, Sym, "export " & Sym & " = global [8 x i64] = zeroinit, align 8");
                                    Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                                    for DI_K in 1 .. SD.Count loop
                                       declare
                                          PT_K : constant String := To_String (SD.Pir_Types (DI_K));
                                          LV_K : constant String := Load_Saved_Slot (Ctx, To_String (SD.Ptrs (DI_K)), PT_K, SD.Aligns (DI_K), True);
                                          W64  : constant String := Emit_Widen_To_I64 (Ctx, LV_K, PT_K, Disc_Ada_Ts (DI_K));
                                          EP_K : constant String := Next_Reg (Ctx.E, "sdeg");
                                       begin
                                          Emit_Inst (Ctx.E, EP_K & " = elem_ptr i64, " & GA & ", " & Img (DI_K - 1));
                                          Emit_Inst (Ctx.E, "store.i64 " & W64 & ", " & EP_K & ", align 8");
                                       end;
                                    end loop;
                                    SD.Ext_Arr_Sym := To_Unbounded_String (Sym);
                                 end;
                              end if;
                           end;
                        end if;
                        -- Capture local constrained-record discriminants into enclosing static-link frame (recursion & multi-inst safe!)
                        if not Ctx.Vars.Contains (Cap_K) and then Ctx.Vars.Contains (Tree_Key (R)) then
                           Cap_K := Tree_Key (R);
                        end if;
                        if not SD.Is_Global
                          and then Ctx.Cur_Subp_Key /= 0 and then Length (Ctx.Cur_Frame_Reg) > 0
                          and then Ctx.Subps.Contains (Ctx.Cur_Subp_Key)
                          and then Ctx.Vars.Contains (Cap_K)
                          and then Ctx.Vars.Element (Cap_K).Owner_Subp = Ctx.Cur_Subp_Key
                          and then Ctx.Vars.Element (Cap_K).Captured_Slot > 0
                        then
                           declare
                              SI_F : constant Subp_Info := Ctx.Subps.Element (Ctx.Cur_Subp_Key);
                              CS   : constant Natural := Ctx.Vars.Element (Cap_K).Captured_Slot;
                              Arr  : constant String := Next_Reg (Ctx.E, "sdar");
                              FP_S : constant String := Next_Reg (Ctx.E, "sdcf");
                           begin
                              Emit_Entry_Alloca (Ctx.E, Arr & " = alloca [8 x i64], align 8");
                              for DI_K in 1 .. SD.Count loop
                                 declare
                                    PT_K : constant String := To_String (SD.Pir_Types (DI_K));
                                    LV_K : constant String := Load_Saved_Slot (Ctx, To_String (SD.Ptrs (DI_K)), PT_K, SD.Aligns (DI_K), False);
                                    W64  : constant String := Emit_Widen_To_I64 (Ctx, LV_K, PT_K, Disc_Ada_Ts (DI_K));
                                    EP_K : constant String := Next_Reg (Ctx.E, "sdep");
                                 begin
                                    Emit_Inst (Ctx.E, EP_K & " = elem_ptr i64, " & Arr & ", " & Img (DI_K - 1));
                                    Emit_Inst (Ctx.E, "store.i64 " & W64 & ", " & EP_K & ", align 8");
                                 end;
                              end loop;
                              Emit_Inst (Ctx.E, FP_S & " = field_ptr " & To_String (SI_F.Frame_Type) & ", " & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (CS));
                              Emit_Inst (Ctx.E, "store.ptr " & Arr & ", " & FP_S & ", align 8");
                              SD.Cap_Slot := CS;
                           end;
                        end if;
                        Ctx.Saved_Type_Discs.Include (RK_Tag, SD);
                     end;
                  end if;
                  -- LRM 3.7.2(7) (c37215*, c37216a, c37217*): validate fixed & active variant component constraints!
                  if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
                     declare
                        procedure Check_Active_CL (CList : TREE) is
                           VP : TREE;
                        begin
                           if Is_Void_Tree (CList) or else KIND (CList) /= DN_COMP_LIST then return; end if;
                           if not Is_Void_Tree (D (AS_DECL_S, CList)) then
                              declare
                                 DL2 : SEQ_TYPE := LIST (D (AS_DECL_S, CList));
                                 DI  : TREE;
                              begin
                                 while not IS_EMPTY (DL2) loop
                                    POP (DL2, DI);
                                    if KIND (DI) = DN_VARIABLE_DECL then
                                       declare
                                          NS2 : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DI));
                                          CID : TREE;
                                       begin
                                          while not IS_EMPTY (NS2) loop
                                             POP (NS2, CID);
                                             Emit_Type_Elab_Checks (Ctx, D (SM_OBJ_TYPE, CID), Depth + 1, Save_Allowed => False);
                                          end loop;
                                       end;
                                    end if;
                                 end loop;
                              end;
                           end if;
                           VP := D (AS_VARIANT_PART, CList);
                           if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
                             and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
                           then
                              declare
                                 D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
                                 DK    : Unsigned_32 := Tree_Key (D_Def);
                              begin
                                 if not Ctx.Vars.Contains (DK) then
                                    DK := Lookup_Record_Field_Key (Ctx, R, D_Def);
                                    if not Ctx.Vars.Contains (DK) and then D_Idx > 0 then
                                       -- Fallback for derived record discriminant name match
                                       declare
                                          Target_Nm : constant String := Sym_Name (D_Def);
                                          DL_S      : SEQ_TYPE := LIST (DS);
                                          D_It      : TREE;
                                          Cur_I     : Natural := 0;
                                       begin
                                          while not IS_EMPTY (DL_S) loop
                                             POP (DL_S, D_It);
                                             if KIND (D_It) = DN_DSCRMT_DECL then
                                                declare
                                                   NS_S : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, D_It));
                                                   ID_S : TREE;
                                                begin
                                                   while not IS_EMPTY (NS_S) loop
                                                      POP (NS_S, ID_S);
                                                      Cur_I := Cur_I + 1;
                                                      if Cur_I <= 8 and then Sym_Name (Canonical_Def (ID_S)) = Target_Nm then
                                                         DK := Disc_Keys (Cur_I);
                                                      end if;
                                                   end loop;
                                                end;
                                             end if;
                                          end loop;
                                       end;
                                    end if;
                                 end if;
                                 if Ctx.Vars.Contains (DK) then
                                    declare
                                       DV_Info : constant Var_Info := Ctx.Vars.Element (DK);
                                       DV64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (DV_Info.Pir_Name), To_String (DV_Info.Pir_Type), DV_Info.Ada_Type);
                                       procedure Handle_Var (C : in out Context; VCL : TREE) is
                                       begin
                                          Check_Active_CL (VCL);
                                       end Handle_Var;
                                       procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                                    begin
                                       Dispatch_V (Ctx, VP, DV64, DV_Info.Ada_Type, "tvp");
                                    end;
                                 end if;
                              end;
                           end if;
                        end Check_Active_CL;
                     begin
                        Check_Active_CL (D (SM_COMP_LIST, BT));
                     end;
                  end if;
               end if;
               Restore_Temp_Vars (Ctx, Bound_Discs);
            end;
         when DN_ARRAY | DN_CONSTRAINED_ARRAY =>
            declare
               BT : constant TREE := Subst_Base_Type (Ctx, R);
            begin
               if KIND (R) = DN_CONSTRAINED_ARRAY and then not Is_Void_Tree (BT) and then KIND (BT) = DN_ARRAY then
                  declare
                     RTI : constant Type_Info := Get_Type_Info (Ctx, R);
                     BTI : constant Type_Info := Get_Type_Info (Ctx, BT);
                     ND  : constant Natural := Natural'Min (RTI.NDims, BTI.NDims);
                  begin
                     for D_I in 1 .. ND loop
                        if not Is_Void_Tree (RTI.Dims (D_I).Idx_Type) and then not Is_Void_Tree (BTI.Dims (D_I).Idx_Type) then
                           declare
                              F64, L64 : Unbounded_String;
                              BIT      : constant TREE := BTI.Dims (D_I).Idx_Type;
                              IT_Pre   : constant TREE := Subst_Resolve_Type (Ctx, RTI.Dims (D_I).Idx_Type);
                           begin
                              if Save_Allowed and then not Is_Void_Tree (IT_Pre) and then not Is_Named_Subtype_Node (Ctx, IT_Pre) then
                                 Ctx.Ext_Type_Range_Syms.Exclude (Tree_Key (IT_Pre));
                              end if;
                              Emit_Index_Bounds (Ctx, RTI.Dims (D_I).Idx_Type, F64, L64);
                              if Save_Allowed and then not RTI.Dims (D_I).Is_Static then
                                 declare
                                    IT_R : constant TREE := Subst_Resolve_Type (Ctx, RTI.Dims (D_I).Idx_Type);
                                    IT_K : constant Unsigned_32 := Tree_Key (IT_R);
                                    Is_Named_Sub : constant Boolean := Is_Named_Subtype_Node (Ctx, IT_R);
                                    Arr_SN : constant TREE := D (XD_SOURCE_NAME, R);
                                    Exp_S  : constant String :=
                                      (if not Is_Named_Sub and then Is_Named_Subtype_Node (Ctx, R)
                                         and then Is_Library_Level (Arr_SN) and then not Is_Predefined_Region_Name (Arr_SN)
                                       then "@ada_sr__" & Qualified_Ada_Name (Arr_SN) & "__d" & Img (D_I)
                                       else "");
                                 begin
                                    if not Is_Named_Sub or else not Ctx.Saved_Type_Ranges.Contains (Inst_Tagged_Key (IT_K, To_String (Ctx.Gen_Inst_Tag))) then
                                       Save_Type_Range_Entry (Ctx, IT_K, To_String (F64), To_String (L64), "i64", 8, Export_Sym => Exp_S);
                                    end if;
                                 end;
                              end if;
                              Emit_Non_Null_Index_Check (Ctx, To_String (F64), To_String (L64), BIT);
                           end;
                        end if;
                     end loop;
                  end;
               end if;
               if not Is_Void_Tree (BT) and then KIND (BT) = DN_ARRAY then
                  Emit_Type_Elab_Checks (Ctx, D (SM_COMP_TYPE, BT), Depth + 1);
               end if;
            end;
         when DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED =>
            declare
               BT  : constant TREE := Subst_Base_Type (Ctx, R);
               Der : constant TREE := D (SM_DERIVED, R);
               Der_R : constant TREE := (if not Is_Void_Tree (Der) then Subst_Resolve_Type (Ctx, Der) else CONST_VOID);
               MT_R : constant TREE :=
                 (if not Is_Void_Tree (Mark_Type) then Subst_Resolve_Type (Ctx, Mark_Type)
                  else CONST_VOID);
               Parent_T : constant TREE :=
                 (if not Is_Void_Tree (MT_R) and then KIND (MT_R) in DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED
                  then MT_R
                  elsif not Is_Void_Tree (Der_R) and then KIND (Der_R) in DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED
                  then Der_R
                  else BT);
               Rng : constant TREE := D (SM_RANGE, R);
            begin
               -- LRM 3.5.7(11) & 3.5.9(10) (c35711a/b, c35904a/b): float DIGITS / fixed DELTA compatibility vs parent subtype
               if Has_Real_Constraint and then not Is_Void_Tree (MT_R) and then not Is_Void_Tree (Parent_T) and then Parent_T /= R then
                  if KIND (R) = DN_FLOAT and then KIND (Parent_T) = DN_FLOAT
                    and then not Is_Void_Tree (D (SM_ACCURACY, R))
                    and then not Is_Void_Tree (D (SM_ACCURACY, Parent_T))
                    and then Has_Static_Val (D (SM_ACCURACY, R))
                    and then Has_Static_Val (D (SM_ACCURACY, Parent_T))
                    and then Eval_Int64 (D (SM_ACCURACY, R)) > Eval_Int64 (D (SM_ACCURACY, Parent_T))
                  then
                     Emit_Always_Raise (Ctx, Prefix => "tdg_u");
                  elsif KIND (R) = DN_FIXED and then KIND (Parent_T) = DN_FIXED
                    and then Fixed_Delta (R) > 0.0 and then Fixed_Delta (Parent_T) > 0.0
                    and then Fixed_Delta (R) < Fixed_Delta (Parent_T)
                  then
                     Emit_Always_Raise (Ctx, Prefix => "tdl_u");
                  end if;
               end if;
               -- Real/discrete range compatibility vs explicit parent subtype mark (c35003d/f, c35711a/b, c35904a/b)
               declare
                  Real_Checked_Static : Boolean := False;
               begin
               if not Is_Void_Tree (MT_R) and then not Is_Void_Tree (Parent_T) and then Parent_T /= R
                 and then KIND (R) in DN_FLOAT | DN_FIXED
                 and then not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE
                 and then Rng /= D (SM_RANGE, Parent_T)
                 and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng)))
                 and then Has_Static_Val (Safe_SM_Value (D (AS_EXP2, Rng)))
               then
                  declare
                     PRng : constant TREE := D (SM_RANGE, Parent_T);
                  begin
                     if not Is_Void_Tree (PRng) and then KIND (PRng) = DN_RANGE
                       and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, PRng)))
                       and then Has_Static_Val (Safe_SM_Value (D (AS_EXP2, PRng)))
                     then
                        Real_Checked_Static := True;
                        declare
                           Lo  : constant IEEE_Float_64 := Eval_Float64 (Safe_SM_Value (D (AS_EXP1, Rng)));
                           Hi  : constant IEEE_Float_64 := Eval_Float64 (Safe_SM_Value (D (AS_EXP2, Rng)));
                           PLo : constant IEEE_Float_64 := Eval_Float64 (Safe_SM_Value (D (AS_EXP1, PRng)));
                           PHi : constant IEEE_Float_64 := Eval_Float64 (Safe_SM_Value (D (AS_EXP2, PRng)));
                        begin
                           -- LRM 3.5(4): bounds must belong to the base type EVEN for a null range (Lo > Hi)!
                           if KIND (R) = DN_FLOAT then
                              declare
                                 BMax : constant IEEE_Float_64 :=
                                   (if Scalar_Bits (Subst_Base_Type (Ctx, R)) <= 32
                                    then 3.4028234663852886E+38 else 1.7976931348623157E+308);
                              begin
                                 if not (Lo = Lo) or else not (Hi = Hi)
                                   or else abs (Lo) > BMax or else abs (Hi) > BMax
                                 then
                                    Emit_Always_Raise (Ctx, Prefix => "trfb_u");
                                 end if;
                              end;
                           elsif KIND (R) = DN_FIXED then
                              declare
                                 TV1, TV2 : Integer_64;
                                 O1, O2   : Boolean;
                              begin
                                 Eval_Fixed_Ticks_Exact_Checked (Safe_SM_Value (D (AS_EXP1, Rng)), R, TV1, O1);
                                 Eval_Fixed_Ticks_Exact_Checked (Safe_SM_Value (D (AS_EXP2, Rng)), R, TV2, O2);
                                 pragma Unreferenced (TV1, TV2);
                                 if O1 or else O2 then
                                    Emit_Always_Raise (Ctx, Prefix => "trxb_u");
                                 end if;
                              end;
                           end if;
                           if Lo <= Hi and then (Lo < PLo or else Hi > PHi) then
                              Emit_Always_Raise (Ctx, Prefix => "trf_u");
                           end if;
                        end;
                     end if;
                  end;
               end if;
               -- DN_RANGE_ATTRIBUTE on scalar subtype (c35003a/b, c36204b/c, c36305a)
               if not Is_Void_Tree (Parent_T) and then Parent_T /= R
                 and then KIND (R) in DN_INTEGER | DN_ENUMERATION
                 and then not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE_ATTRIBUTE
               then
                  declare
                     RT_U, Lo_U, Hi_U : Unbounded_String;
                     NE  : constant String := Next_Reg (Ctx.E, "trne");
                     L_C : constant String := Next_Label (Ctx.E, "trc");
                     L_O : constant String := Next_Label (Ctx.E, "tro");
                  begin
                     Emit_Discrete_Range (Ctx, Rng, RT_U, Lo_U, Hi_U);
                     -- Check bounds in canonical signed i64 BEFORE narrowing so out-of-range bounds never wrap
                     declare
                        L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Lo_U), To_String (RT_U), Parent_T);
                        H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Hi_U), To_String (RT_U), Parent_T);
                     begin
                        Emit_Inst (Ctx.E, NE & " = cmp_le_s.i64 " & L64 & ", " & H64);
                        Emit_Term (Ctx.E, "br " & NE & ", " & L_C & ", " & L_O);
                        Emit_Label (Ctx.E, L_C);
                        Emit_Range_Check (Ctx, L64, "i64", Parent_T);
                        Emit_Range_Check (Ctx, H64, "i64", Parent_T);
                        Emit_Term (Ctx.E, "jmp " & L_O);
                        Emit_Label (Ctx.E, L_O);
                        if Save_Allowed then
                           declare
                              SN_R : constant TREE := D (XD_SOURCE_NAME, R);
                              Exp_S : constant String :=
                                (if Is_Named_Subtype_Node (Ctx, R) and then Has_Dynamic_Scalar_Range (R)
                                   and then Is_Library_Level (SN_R) and then not Is_Predefined_Region_Name (SN_R)
                                 then "@ada_sr__" & Qualified_Ada_Name (SN_R) else "");
                           begin
                              Save_Type_Range_Entry (Ctx, Tree_Key (R), L64, H64, "i64", 8, Export_Sym => Exp_S);
                           end;
                        end if;
                     end;
                  end;
               elsif not Is_Void_Tree (Parent_T) and then Parent_T /= R
                 and then not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE
                 and then Rng /= D (SM_RANGE, Parent_T)
                 and then (KIND (R) in DN_INTEGER | DN_ENUMERATION or else not Real_Checked_Static)
               then
                  declare
                     PTI : constant Type_Info := Get_Type_Info (Ctx, Parent_T);
                     PT  : constant String := To_String (PTI.Pir_Type);
                     Save_PT : Unbounded_String := PTI.Pir_Type;
                     Save_Al : Natural := PTI.Align;
                     R1  : Unbounded_String;
                     R2  : Unbounded_String;
                     NE  : constant String := Next_Reg (Ctx.E, "tsne");
                     L_C : constant String := Next_Label (Ctx.E, "tsc");
                     L_O : constant String := Next_Label (Ctx.E, "tso");

                     function Emit_Fixed_Range_Bound (Exp_N : TREE; Pfx : String) return Boolean is
                        SV  : constant TREE := Safe_SM_Value (Exp_N);
                        TV  : Integer_64;
                        Ovf : Boolean;
                     begin
                        if Has_Static_Val (SV) then
                           Eval_Fixed_Ticks_Exact_Checked (SV, R, TV, Ovf);
                           if Ovf and then Ctx.Enable_Checks then
                              Emit_Always_Raise (Ctx, Prefix => Pfx & "_u");
                              return False;
                           end if;
                           declare
                              CR : constant String := Emit_Int_Const (Ctx, TV, PT, Pfx);
                           begin
                              if Pfx = "fxb1" then R1 := To_Unbounded_String (CR); else R2 := To_Unbounded_String (CR); end if;
                           end;
                        else
                           declare
                              EV : constant Expr_Val := Emit_Expr (Ctx, Exp_N, Parent_T);
                              VR : constant String :=
                                (if To_String (EV.Pir_Type) = "f32" or else To_String (EV.Pir_Type) = "f64"
                                 then Emit_F64_To_Fixed_Ticks (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), R, PT)
                                 else Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), PT));
                           begin
                              if Pfx = "fxb1" then R1 := To_Unbounded_String (VR); else R2 := To_Unbounded_String (VR); end if;
                           end;
                        end if;
                        return True;
                     end Emit_Fixed_Range_Bound;
                  begin
                     if KIND (R) = DN_FIXED then
                        if not Emit_Fixed_Range_Bound (D (AS_EXP1, Rng), "fxb1") then
                           if not Was_Active then Ctx.Elab_Active_Types.Exclude (Tree_Key (R)); end if;
                           return;
                        end if;
                        if not Emit_Fixed_Range_Bound (D (AS_EXP2, Rng), "fxb2") then
                           if not Was_Active then Ctx.Elab_Active_Types.Exclude (Tree_Key (R)); end if;
                           return;
                        end if;
                     else
                        declare
                           E1 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Rng), Parent_T);
                           E2 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Rng), Parent_T);
                        begin
                           if KIND (R) in DN_INTEGER | DN_ENUMERATION then
                              -- Check discrete bounds in canonical signed i64 so out-of-range bounds never wrap!
                              R1      := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (E1.Reg), To_String (E1.Pir_Type), E1.Ada_Type));
                              R2      := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (E2.Reg), To_String (E2.Pir_Type), E2.Ada_Type));
                              Save_PT := To_Unbounded_String ("i64");
                              Save_Al := 8;
                           else
                              R1 := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E1.Reg), To_String (E1.Pir_Type), PT,
                                      Is_Unsigned => Is_Unsigned_Scalar (E1.Ada_Type, To_String (E1.Pir_Type))));
                              R2 := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E2.Reg), To_String (E2.Pir_Type), PT,
                                      Is_Unsigned => Is_Unsigned_Scalar (E2.Ada_Type, To_String (E2.Pir_Type))));
                           end if;
                        end;
                     end if;
                     declare
                        Cmp_PT : constant String := To_String (Save_PT);
                     begin
                        if Cmp_PT = "f32" or else Cmp_PT = "f64" then
                           Emit_Inst (Ctx.E, NE & " = fcmp_ole." & Cmp_PT & " " & To_String (R1) & ", " & To_String (R2));
                        else
                           Emit_Inst (Ctx.E, NE & " = cmp_le_s." & Cmp_PT & " " & To_String (R1) & ", " & To_String (R2));
                        end if;
                        Emit_Term (Ctx.E, "br " & NE & ", " & L_C & ", " & L_O);
                        Emit_Label (Ctx.E, L_C);
                        Emit_Range_Check (Ctx, To_String (R1), Cmp_PT, Parent_T);
                        Emit_Range_Check (Ctx, To_String (R2), Cmp_PT, Parent_T);
                        Emit_Term (Ctx.E, "jmp " & L_O);
                        Emit_Label (Ctx.E, L_O);
                        -- Save pre-evaluated bounds so subsequent range checks do NOT re-evaluate side effects (c32001a, c32107a)
                        if Save_Allowed then
                           declare
                              SN_R : constant TREE := D (XD_SOURCE_NAME, R);
                              Exp_S : constant String :=
                                (if Is_Named_Subtype_Node (Ctx, R) and then Has_Dynamic_Scalar_Range (R)
                                   and then Is_Library_Level (SN_R) and then not Is_Predefined_Region_Name (SN_R)
                                 then "@ada_sr__" & Qualified_Ada_Name (SN_R) else "");
                           begin
                              Save_Type_Range_Entry (Ctx, Tree_Key (R), To_String (R1), To_String (R2), Cmp_PT, Save_Al, Export_Sym => Exp_S);
                           end;
                        end if;
                     end;
                  end;
               end if;
               end;
            end;
         when DN_ACCESS | DN_CONSTRAINED_ACCESS =>
            Emit_Type_Elab_Checks (Ctx, D (SM_DESIG_TYPE, R), Depth + 1, Save_Allowed => Save_Allowed,
              Mark_Type => Mark_Type, Has_Real_Constraint => Has_Real_Constraint);
         when DN_RECORD =>
            declare
               DS : constant TREE := D (SM_DISCRIMINANT_S, R);
               CL : constant TREE := D (SM_COMP_LIST, R);
               Has_Discs : constant Boolean := not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS));

               procedure Pre_Eval_Expr (E : TREE; Tgt_T : TREE) is
               begin
                  if Is_Void_Tree (E) or else Has_Static_Val (Safe_SM_Value (E))
                    or else Expr_Has_Unbound_Discr (Ctx, E)
                    or else Ctx.Saved_Expr_Vals.Contains (Tree_Key (E))
                  then
                     return;
                  end if;
                  declare
                     EV : constant Expr_Val := Emit_Expr (Ctx, E, Tgt_T);
                     SE : Saved_Expr_Info;
                  begin
                     if EV.Kind = EK_Scalar then
                        Save_Scalar_Slot (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Align, SE.Ptr_Reg, SE.Is_Global);
                        SE.Pir_Type   := EV.Pir_Type;
                        SE.Ada_Type   := EV.Ada_Type;
                        SE.Align      := EV.Align;
                        SE.Owner_Subp := Ctx.Cur_Subp_Key;
                        Ctx.Saved_Expr_Vals.Include (Tree_Key (E), SE);
                     end if;
                  end;
               end Pre_Eval_Expr;

               procedure Pre_Eval_Comp_Type
                 (CT_Raw      : TREE;
                  Comp_Mark   : TREE := CONST_VOID;
                  Comp_Real_C : Boolean := False)
               is
                  CT : constant TREE := Subst_Resolve_Type (Ctx, CT_Raw);
               begin
                  if Is_Void_Tree (CT) then return; end if;
                  if KIND (CT) = DN_CONSTRAINED_RECORD then
                     declare
                        CS : constant TREE := D (SM_NORMALIZED_DSCRMT_S, CT);
                     begin
                        if not Is_Void_Tree (CS) then
                           if not Expr_Has_Unbound_Discr (Ctx, CS) then
                              Emit_Type_Elab_Checks (Ctx, CT, Depth + 1, Mark_Type => Comp_Mark, Has_Real_Constraint => Comp_Real_C);
                           else
                              -- LRM 3.7.2(5) (c37213a..d): evaluate non-discriminant exprs NOW, defer range check until record is constrained!
                              declare
                                 CL2 : SEQ_TYPE := LIST (CS);
                                 CE  : TREE;
                              begin
                                 while not IS_EMPTY (CL2) loop
                                    POP (CL2, CE);
                                    Pre_Eval_Expr (CE, CONST_VOID);
                                 end loop;
                              end;
                           end if;
                        end if;
                     end;
                  elsif KIND (CT) = DN_CONSTRAINED_ARRAY then
                     declare
                        IS_N : constant TREE := D (SM_INDEX_SUBTYPE_S, CT);
                        Has_D : Boolean := False;
                     begin
                        if not Is_Void_Tree (IS_N) then
                           declare
                              IL : SEQ_TYPE := LIST (IS_N);
                              IT : TREE;
                           begin
                              while not IS_EMPTY (IL) loop
                                 POP (IL, IT);
                                 if Expr_Has_Unbound_Discr (Ctx, IT) then
                                    Has_D := True;
                                 end if;
                              end loop;
                           end;
                           if not Has_D then
                              Emit_Type_Elab_Checks (Ctx, CT, Depth + 1, Mark_Type => Comp_Mark, Has_Real_Constraint => Comp_Real_C);
                           else
                              declare
                                 IL : SEQ_TYPE := LIST (IS_N);
                                 IT : TREE;
                              begin
                                 while not IS_EMPTY (IL) loop
                                    POP (IL, IT);
                                    declare
                                       RI  : constant TREE := Subst_Resolve_Type (Ctx, IT);
                                       Rng : constant TREE := (if not Is_Void_Tree (RI) and then KIND (RI) in DN_INTEGER | DN_ENUMERATION then D (SM_RANGE, RI) else CONST_VOID);
                                    begin
                                       if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                                          Pre_Eval_Expr (D (AS_EXP1, Rng), CONST_VOID);
                                          Pre_Eval_Expr (D (AS_EXP2, Rng), CONST_VOID);
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;
                        end if;
                     end;
                  elsif KIND (CT) = DN_CONSTRAINED_ACCESS then
                     Pre_Eval_Comp_Type (D (SM_DESIG_TYPE, CT), Comp_Mark, Comp_Real_C);
                  elsif not Has_Discs or else KIND (CT) in DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED then
                     Emit_Type_Elab_Checks (Ctx, CT, Depth + 1, Mark_Type => Comp_Mark, Has_Real_Constraint => Comp_Real_C);
                  end if;
               end Pre_Eval_Comp_Type;

               procedure Walk_CL (CList : TREE) is
                  VP : TREE;
               begin
                  if Is_Void_Tree (CList) or else KIND (CList) /= DN_COMP_LIST then return; end if;
                  if not Is_Void_Tree (D (AS_DECL_S, CList)) then
                     declare
                        DL : SEQ_TYPE := LIST (D (AS_DECL_S, CList));
                        It : TREE;
                     begin
                        while not IS_EMPTY (DL) loop
                           POP (DL, It);
                           if KIND (It) = DN_VARIABLE_DECL then
                              declare
                                 NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, It));
                                 CID : TREE;
                                 TD_C : constant TREE := D (AS_TYPE_DEF, It);
                                 CMark : constant TREE :=
                                   (if not Is_Void_Tree (TD_C) and then KIND (TD_C) = DN_SUBTYPE_INDICATION
                                      and then not Is_Void_Tree (D (AS_NAME, TD_C))
                                      and then not Is_Void_Tree (Get_Name_Defn (D (AS_NAME, TD_C)))
                                      and then KIND (Get_Name_Defn (D (AS_NAME, TD_C))) in CLASS_TYPE_NAME
                                    then D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, TD_C)))
                                    else CONST_VOID);
                                 CReal : constant Boolean :=
                                   not Is_Void_Tree (TD_C) and then KIND (TD_C) = DN_SUBTYPE_INDICATION
                                   and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_C))
                                   and then KIND (D (AS_CONSTRAINT, TD_C)) in DN_FLOAT_CONSTRAINT | DN_FIXED_CONSTRAINT;
                              begin
                                 while not IS_EMPTY (NS) loop
                                    POP (NS, CID);
                                    declare
                                       CT_W  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, CID));
                                       CID_K : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
                                       Tag_C : constant String := To_String (Ctx.Gen_Inst_Tag);
                                       CK_T  : constant Unsigned_32 := Inst_Tagged_Key (CID_K, Tag_C);
                                       CT_K  : constant Unsigned_32 :=
                                         (if not Is_Void_Tree (CT_W) then Inst_Tagged_Key (Tree_Key (CT_W), Tag_C) else 0);
                                    begin
                                       if not Is_Void_Tree (CT_W) and then CT_W /= Subst_Resolve_Type (Ctx, CMark) then
                                          Ctx.Saved_Type_Ranges.Exclude (CT_K);
                                          Ctx.Saved_Type_Discs.Exclude (CT_K);
                                          if KIND (CT_W) = DN_CONSTRAINED_ARRAY then
                                             declare
                                                TI_W : constant Type_Info := Get_Type_Info (Ctx, CT_W);
                                             begin
                                                for D_I in 1 .. TI_W.NDims loop
                                                   if not Is_Void_Tree (TI_W.Dims (D_I).Idx_Type) then
                                                      declare
                                                         IT_W : constant TREE := Subst_Resolve_Type (Ctx, TI_W.Dims (D_I).Idx_Type);
                                                         SN_W : constant TREE := D (XD_SOURCE_NAME, IT_W);
                                                         Is_Named_W : constant Boolean :=
                                                           not Is_Void_Tree (SN_W) and then KIND (SN_W) in CLASS_TYPE_NAME
                                                           and then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, SN_W)) = IT_W;
                                                      begin
                                                         if not Is_Named_W then
                                                            Ctx.Saved_Type_Ranges.Exclude (Inst_Tagged_Key (Tree_Key (IT_W), Tag_C));
                                                         end if;
                                                      end;
                                                   end if;
                                                end loop;
                                             end;
                                          elsif KIND (CT_W) = DN_CONSTRAINED_ACCESS then
                                             declare
                                                DT_W : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, CT_W));
                                             begin
                                                if not Is_Void_Tree (DT_W) then
                                                   Ctx.Saved_Type_Ranges.Exclude (Inst_Tagged_Key (Tree_Key (DT_W), Tag_C));
                                                   Ctx.Saved_Type_Discs.Exclude (Inst_Tagged_Key (Tree_Key (DT_W), Tag_C));
                                                   if KIND (DT_W) = DN_CONSTRAINED_ARRAY then
                                                      declare
                                                         TI_D : constant Type_Info := Get_Type_Info (Ctx, DT_W);
                                                      begin
                                                         for D_I in 1 .. TI_D.NDims loop
                                                            if not Is_Void_Tree (TI_D.Dims (D_I).Idx_Type) then
                                                               Ctx.Saved_Type_Ranges.Exclude
                                                                 (Inst_Tagged_Key (Tree_Key (Subst_Resolve_Type (Ctx, TI_D.Dims (D_I).Idx_Type)), Tag_C));
                                                            end if;
                                                         end loop;
                                                      end;
                                                   end if;
                                                end if;
                                             end;
                                          end if;
                                       end if;
                                       Pre_Eval_Comp_Type (D (SM_OBJ_TYPE, CID), CMark, CReal);
                                       -- Save per-component bounds/discriminants under CK_T so multi-component decls (c37003a, LRM 3.7(2)) keep distinct slots!
                                       if not Is_Void_Tree (CT_W) then
                                          if Ctx.Saved_Type_Discs.Contains (CT_K) then
                                             Ctx.Saved_Type_Discs.Include (CK_T, Ctx.Saved_Type_Discs.Element (CT_K));
                                             Ctx.Saved_Var_Discs.Include (CK_T, Ctx.Saved_Type_Discs.Element (CT_K));
                                          elsif Ctx.Saved_Type_Ranges.Contains (CT_K) then
                                             Ctx.Saved_Type_Ranges.Include (CK_T, Ctx.Saved_Type_Ranges.Element (CT_K));
                                             Ctx.Saved_Var_Ranges.Include (CK_T, Ctx.Saved_Type_Ranges.Element (CT_K));
                                          elsif KIND (CT_W) = DN_CONSTRAINED_ARRAY then
                                             declare
                                                TI_W : constant Type_Info := Get_Type_Info (Ctx, CT_W);
                                             begin
                                                for D_I in 1 .. Natural'Min (TI_W.NDims, Max_Array_Dims) loop
                                                   if not Is_Void_Tree (TI_W.Dims (D_I).Idx_Type) then
                                                      declare
                                                         IK : constant Unsigned_32 :=
                                                           Inst_Tagged_Key (Tree_Key (Subst_Resolve_Type (Ctx, TI_W.Dims (D_I).Idx_Type)), Tag_C);
                                                      begin
                                                         if Ctx.Saved_Type_Ranges.Contains (IK) then
                                                            if D_I = 1 then
                                                               Ctx.Saved_Type_Ranges.Include (CK_T, Ctx.Saved_Type_Ranges.Element (IK));
                                                               Ctx.Saved_Var_Ranges.Include (CK_T, Ctx.Saved_Type_Ranges.Element (IK));
                                                            end if;
                                                            Ctx.Saved_Var_Acc_Ranges.Include
                                                              (Inst_Tagged_Key (CID_K, Tag_C & "_cd" & Img (D_I)),
                                                               Ctx.Saved_Type_Ranges.Element (IK));
                                                         end if;
                                                      end;
                                                   end if;
                                                end loop;
                                             end;
                                          elsif KIND (CT_W) = DN_CONSTRAINED_ACCESS then
                                             declare
                                                DT_W : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, CT_W));
                                                DT_K : constant Unsigned_32 :=
                                                  (if not Is_Void_Tree (DT_W) then Inst_Tagged_Key (Tree_Key (DT_W), Tag_C) else 0);
                                             begin
                                                if not Is_Void_Tree (DT_W) then
                                                   if Ctx.Saved_Type_Discs.Contains (DT_K) then
                                                      Ctx.Saved_Type_Discs.Include (CK_T, Ctx.Saved_Type_Discs.Element (DT_K));
                                                      Ctx.Saved_Var_Discs.Include (CK_T, Ctx.Saved_Type_Discs.Element (DT_K));
                                                   elsif Ctx.Saved_Type_Ranges.Contains (DT_K) then
                                                      Ctx.Saved_Type_Ranges.Include (CK_T, Ctx.Saved_Type_Ranges.Element (DT_K));
                                                      Ctx.Saved_Var_Ranges.Include (CK_T, Ctx.Saved_Type_Ranges.Element (DT_K));
                                                   elsif KIND (DT_W) = DN_CONSTRAINED_ARRAY then
                                                      declare
                                                         TI_D : constant Type_Info := Get_Type_Info (Ctx, DT_W);
                                                      begin
                                                         for D_I in 1 .. Natural'Min (TI_D.NDims, Max_Array_Dims) loop
                                                            if not Is_Void_Tree (TI_D.Dims (D_I).Idx_Type) then
                                                               declare
                                                                  IK : constant Unsigned_32 :=
                                                                    Inst_Tagged_Key (Tree_Key (Subst_Resolve_Type (Ctx, TI_D.Dims (D_I).Idx_Type)), Tag_C);
                                                               begin
                                                                  if Ctx.Saved_Type_Ranges.Contains (IK) then
                                                                     if D_I = 1 then
                                                                        Ctx.Saved_Type_Ranges.Include (CK_T, Ctx.Saved_Type_Ranges.Element (IK));
                                                                     end if;
                                                                     Ctx.Saved_Var_Acc_Ranges.Include
                                                                       (Inst_Tagged_Key (CID_K, Tag_C & "_vd" & Img (D_I)),
                                                                        Ctx.Saved_Type_Ranges.Element (IK));
                                                                  end if;
                                                               end;
                                                            end if;
                                                         end loop;
                                                      end;
                                                   end if;
                                                end if;
                                             end;
                                          end if;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;
                        end loop;
                     end;
                  end if;
                  VP := D (AS_VARIANT_PART, CList);
                  if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
                    and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
                  then
                     declare
                        VL : SEQ_TYPE := LIST (D (AS_VARIANT_S, VP));
                        VN : TREE;
                     begin
                        while not IS_EMPTY (VL) loop
                           POP (VL, VN);
                           if KIND (VN) = DN_VARIANT then
                              Walk_CL (D (AS_COMP_LIST, VN));
                           end if;
                        end loop;
                     end;
                  end if;
               end Walk_CL;
            begin
               if not Is_Void_Tree (CL) and then KIND (CL) = DN_COMP_LIST then
                  Walk_CL (CL);
               end if;
            end;
         when others =>
            null;
      end case;
      end;
      if not Was_Active then
         Ctx.Elab_Active_Types.Exclude (Tree_Key (R));
      end if;
   end Emit_Type_Elab_Checks;

   function Emit_Actual_Constrained (Ctx : in out Context; Act : TREE) return String is
      N   : TREE := Act;
      Con : Boolean := True;

      function Root_Is_Always_Constrained (Expr : TREE) return Boolean is
         Cur : TREE := Expr;
      begin
         for Step in 1 .. 32 loop
            exit when Is_Void_Tree (Cur);
            case KIND (Cur) is
               when DN_PARENTHESIZED =>
                  Cur := D (AS_EXP, Cur);
               when DN_CONVERSION =>
                  declare
                     CT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Cur));
                  begin
                     if not Is_Void_Tree (CT) and then KIND (CT) = DN_CONSTRAINED_RECORD then
                        return True;
                     end if;
                  end;
                  Cur := D (AS_EXP, Cur);
               when DN_FUNCTION_CALL | DN_NULLARY_CALL | DN_AGGREGATE | DN_QUALIFIED =>
                  return True;
               when DN_ALL =>
                  -- LRM 3.7.4(3): P.all itself is constrained (handled at top level),
                  -- but subcomponents of an allocated object (P.all.Comp, P.Comp, P_Arr(I))
                  -- are NOT constrained unless their own subtype is constrained!
                  return False;
               when DN_SELECTED =>
                  declare
                     Des : constant TREE := D (AS_DESIGNATOR, Cur);
                     Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
                  begin
                     if not Is_Void_Tree (Def) and then KIND (Def) not in DN_COMPONENT_ID | DN_DISCRIMINANT_ID then
                        -- Package.Obj
                        Cur := Des;
                     else
                        -- Record component: implicit access deref does NOT constrain a subcomponent (LRM 3.7.4(3))
                        declare
                           Pfx_E : constant TREE := D (AS_NAME, Cur);
                           Pfx_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E));
                        begin
                           if Is_Access_Type (Pfx_T) then
                              return False;
                           end if;
                           Cur := Pfx_E;
                        end;
                     end if;
                  end;
               when DN_INDEXED | DN_SLICE =>
                  declare
                     Pfx_E : constant TREE := D (AS_NAME, Cur);
                     Pfx_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E));
                  begin
                     if Is_Access_Type (Pfx_T) then
                        return False;
                     end if;
                     Cur := Pfx_E;
                  end;
               when DN_USED_OBJECT_ID =>
                  declare
                     Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Cur)));
                  begin
                     if not Is_Void_Tree (Def) and then KIND (Def) in DN_CONSTANT_ID | DN_IN_ID then
                        return True;
                     elsif not Is_Void_Tree (Def) and then KIND (Def) = DN_VARIABLE_ID
                       and then DB (SM_RENAMES_OBJ, Def)
                       and then not Is_Void_Tree (D (SM_INIT_EXP, Def))
                     then
                        Cur := D (SM_INIT_EXP, Def);
                     else
                        return False;
                     end if;
                  end;
               when others =>
                  return False;
            end case;
         end loop;
         return False;
      end Root_Is_Always_Constrained;
   begin
      while not Is_Void_Tree (N) and then KIND (N) in DN_PARENTHESIZED | DN_CONVERSION loop
         -- P3-3.4: View conversion to a constrained record subtype IS constrained!
         if KIND (N) = DN_CONVERSION then
            declare
               CT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, N));
            begin
               if not Is_Void_Tree (CT) and then KIND (CT) = DN_CONSTRAINED_RECORD then
                  declare
                     RC : constant String := Next_Reg (Ctx.E, "acon");
                  begin
                     Emit_Inst (Ctx.E, RC & " = const.i8 1");
                     return RC;
                  end;
               end if;
            end;
         end if;
         N := D (AS_EXP, N);
      end loop;
      if not Is_Void_Tree (N) then
         if KIND (N) = DN_USED_OBJECT_ID
           or else (KIND (N) = DN_SELECTED
                    and then not Is_Void_Tree (Get_Name_Defn (D (AS_DESIGNATOR, N)))
                    and then KIND (Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_DESIGNATOR, N)))))
                             not in DN_COMPONENT_ID | DN_DISCRIMINANT_ID)
         then
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (N)));
            begin
               if not Is_Void_Tree (Def) and then Ctx.Vars.Contains (Tree_Key (Def)) then
                  declare
                     VI : constant Var_Info := Ctx.Vars.Element (Tree_Key (Def));
                  begin
                     if VI.Owner_Subp = Ctx.Cur_Subp_Key and then Length (VI.Constrained_Reg) > 0 then
                        return To_String (VI.Constrained_Reg);
                     elsif Length (VI.Con_Global) > 0 then
                        declare
                           GA : constant String := Next_Reg (Ctx.E, "cga");
                           GV : constant String := Next_Reg (Ctx.E, "cgv");
                        begin
                           Emit_Inst (Ctx.E, GA & " = addr " & To_String (VI.Con_Global));
                           Emit_Inst (Ctx.E, GV & " = load.i8 " & GA & ", align 1");
                           return GV;
                        end;
                     elsif VI.Con_Captured_Slot > 0 and then VI.Owner_Subp /= 0 and then VI.Owner_Subp /= Ctx.Cur_Subp_Key then
                        declare
                           FP : constant String := Emit_Captured_Slot_Ptr (Ctx, VI.Owner_Subp, VI.Con_Captured_Slot);
                        begin
                           if FP /= "0" then
                              declare
                                 CP : constant String := Next_Reg (Ctx.E, "ccp");
                                 CV : constant String := Next_Reg (Ctx.E, "ccv");
                              begin
                                 Emit_Inst (Ctx.E, CP & " = load.ptr " & FP & ", align 8");
                                 Emit_Inst (Ctx.E, CV & " = load.i8 " & CP & ", align 1");
                                 return CV;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               elsif not Is_Void_Tree (Def) and then KIND (Def) = DN_VARIABLE_ID
                 and then DB (SM_RENAMES_OBJ, Def)
                 and then (Is_Library_Level (Def) or else Ctx.In_Subunit)
               then
                  declare
                     TS_R : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                  begin
                     if Get_Type_Info (Ctx, TS_R).Kind = TK_Record then
                        declare
                           CSym : constant String := "@ada_rnc__" & Qualified_Ada_Name (Def);
                           CA   : constant String := Next_Reg (Ctx.E, "erca");
                           CV   : constant String := Next_Reg (Ctx.E, "ercv");
                           SK   : constant String := (if Is_Library_Level (Def) then "global " else "tls ");
                        begin
                           Add_Global_Decl (Ctx.E, CSym, "extern " & CSym & " = " & SK & "i8, align 1");
                           Emit_Inst (Ctx.E, CA & " = addr " & CSym);
                           Emit_Inst (Ctx.E, CV & " = load.i8 " & CA & ", align 1");
                           return CV;
                        end;
                     end if;
                  end;
               elsif not Is_Void_Tree (Def) and then KIND (Def) in DN_OUT_ID | DN_IN_OUT_ID then
                  -- Separate subunit accessing parent subprogram's mutable record formal parameter!
                  declare
                     TS_P : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                  begin
                     if Get_Type_Info (Ctx, TS_P).Kind = TK_Record
                       and then KIND (TS_P) /= DN_CONSTRAINED_RECORD
                       and then Record_Has_Default_Discs (Ctx, TS_P)
                     then
                        declare
                           CSym : constant String := "@ada_con__" & Qualified_Ada_Name (Def);
                           CA   : constant String := Next_Reg (Ctx.E, "epca");
                           CV   : constant String := Next_Reg (Ctx.E, "epcv");
                        begin
                           Add_Global_Decl (Ctx.E, CSym, "extern " & CSym & " = tls i8, align 1");
                           Emit_Inst (Ctx.E, CA & " = addr " & CSym);
                           Emit_Inst (Ctx.E, CV & " = load.i8 " & CA & ", align 1");
                           return CV;
                        end;
                     end if;
                  end;
               end if;
               if not Is_Void_Tree (Def) then
                  if KIND (Def) = DN_CONSTANT_ID or else KIND (Def) = DN_IN_ID then
                     Con := True;
                  else
                     declare
                        TS  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                        VTS : constant TREE :=
                          (if Ctx.Vars.Contains (Tree_Key (Def))
                           then Subst_Resolve_Type (Ctx, Ctx.Vars.Element (Tree_Key (Def)).Ada_Type)
                           else CONST_VOID);
                     begin
                        if (not Is_Void_Tree (VTS) and then KIND (VTS) = DN_CONSTRAINED_RECORD)
                          or else (not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_RECORD)
                        then
                           Con := True;
                        elsif Record_Has_Default_Discs (Ctx, TS) then
                           Con := False;
                        else
                           Con := True;
                        end if;
                     end;
                  end if;
               end if;
            end;
         elsif KIND (N) in DN_ALL | DN_FUNCTION_CALL | DN_NULLARY_CALL | DN_AGGREGATE | DN_QUALIFIED then
            Con := True;
         elsif KIND (N) in DN_SELECTED | DN_INDEXED | DN_SLICE then
            declare
               TS : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, N));
            begin
               if Root_Is_Always_Constrained (N) then
                  Con := True;
               elsif not Is_Void_Tree (TS) and then KIND (TS) = DN_CONSTRAINED_RECORD then
                  Con := True;
               elsif Record_Has_Default_Discs (Ctx, TS) then
                  Con := False;
               else
                  Con := True;
               end if;
            end;
         end if;
      end if;
      declare
         R : constant String := Next_Reg (Ctx.E, "acon");
      begin
         Emit_Inst (Ctx.E, R & " = const.i8 " & (if Con then "1" else "0"));
         return R;
      end;
   end Emit_Actual_Constrained;

end Cg_Expr;
