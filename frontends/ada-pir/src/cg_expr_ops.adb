-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Composite;
with Cg_Expr_Arrays;
with Cg_Expr_Scalar;

package body Cg_Expr_Ops is

   function Rec_Comp_List (BR : TREE) return TREE is
   begin
      if not Is_Void_Tree (BR) and then KIND (BR) = DN_RECORD then
         return D (SM_COMP_LIST, BR);
      end if;
      return CONST_VOID;
   end Rec_Comp_List;

   function Rel_Cmp_Op
     (Op_Pos  : Integer;
      Is_Real : Boolean;
      Is_Uns  : Boolean) return String
   is
   begin
      if Is_Real then
         if Op_Pos = 9 then
            return "fcmp_olt";
         elsif Op_Pos = 10 then
            return "fcmp_ole";
         elsif Op_Pos = 11 then
            return "fcmp_ogt";
         else
            return "fcmp_oge";
         end if;
      elsif Is_Uns then
         if Op_Pos = 9 then
            return "cmp_lt_u";
         elsif Op_Pos = 10 then
            return "cmp_le_u";
         elsif Op_Pos = 11 then
            return "cmp_gt_u";
         else
            return "cmp_ge_u";
         end if;
      else
         if Op_Pos = 9 then
            return "cmp_lt_s";
         elsif Op_Pos = 10 then
            return "cmp_le_s";
         elsif Op_Pos = 11 then
            return "cmp_gt_s";
         else
            return "cmp_ge_s";
         end if;
      end if;
   end Rel_Cmp_Op;

   -- Shared helper: widen 'Size-packed integer operands (i8/i16/i32) to T'Base's signed arithmetic width
   function Widen_Int_Arith_Type
     (Ctx    : Context;
      Cur_PT : String;
      T1     : TREE;
      T2     : TREE := CONST_VOID) return String
   is
      Base_T : TREE;
      W_PT   : Unbounded_String := To_Unbounded_String (Cur_PT);
      St_B   : Boolean;
      BLo, BHi : Integer_64;
   begin
      if (Cur_PT /= "i8" and then Cur_PT /= "i16" and then Cur_PT /= "i32") then
         return Cur_PT;
      end if;
      if Is_Integer_Type (T1) then
         Base_T := Subst_Base_Type (Ctx, T1);
      elsif not Is_Void_Tree (T2) and then Is_Integer_Type (T2) then
         Base_T := Subst_Base_Type (Ctx, T2);
      elsif Is_Fixed_Type (T1) or else (not Is_Void_Tree (T2) and then Is_Fixed_Type (T2)) then
         if Cur_PT = "i8" or else Cur_PT = "i16" then
            return "i32";
         end if;
         return Cur_PT;
      else
         return Cur_PT;
      end if;
      Get_Discrete_Bounds (Base_T, St_B, BLo, BHi);
      if not St_B or else BLo < -2147483648 or else BHi > 2147483647 then
         W_PT := To_Unbounded_String ("i64");
      elsif BLo < -32768 or else BHi > 32767 then
         W_PT := To_Unbounded_String ("i32");
      elsif Cur_PT = "i8" then
         W_PT := To_Unbounded_String ("i16");
      end if;
      if (Is_Unsigned_Scalar (T1, Cur_PT)
          or else (not Is_Void_Tree (T2) and then Is_Unsigned_Scalar (T2, Cur_PT)))
        and then To_String (W_PT) = Cur_PT
      then
         if Cur_PT = "i8" then
            W_PT := To_Unbounded_String ("i16");
         elsif Cur_PT = "i16" then
            W_PT := To_Unbounded_String ("i32");
         else
            W_PT := To_Unbounded_String ("i64");
         end if;
      end if;
      return To_String (W_PT);
   end Widen_Int_Arith_Type;

   function Effective_Align (Base_Al, Val_Al : Natural) return Natural is
      B : constant Natural := Max_Nat (1, Base_Al);
      V : Natural;
   begin
      if Val_Al > 0 then
         V := Val_Al;
      else
         V := B;
      end if;
      return Max_Nat (1, Min_Nat (B, V));
   end Effective_Align;

   function Target_Chunk_Bytes (Ctx : Context) return Natural is
   begin
      if Target_Ptr_Bytes (Ctx) <= 2 then
         if Target_Ptr_Align (Ctx) <= 1 then
            return 1;
         else
            return 2;
         end if;
      elsif Target_Ptr_Bytes (Ctx) <= 4 then
         return 4;
      else
         return 8;
      end if;
   end Target_Chunk_Bytes;

   function Word_Pir_Ty (B : Natural) return String is
   begin
      if B = 1 then
         return "i8";
      elsif B = 2 then
         return "i16";
      elsif B = 4 then
         return "i32";
      else
         return "i64";
      end if;
   end Word_Pir_Ty;

   function Unpacked_Bool_Not_Mask (B : Natural) return String is
   begin
      if B = 1 then
         return "1";
      elsif B = 2 then
         return "257";
      elsif B = 4 then
         return "16843009";
      else
         return "72340172838076673";
      end if;
   end Unpacked_Bool_Not_Mask;

   -- Format compile-time trailing-bit mask for a B-byte (1, 2, 4, 8) bit-packed Boolean array
   -- with SLen < 8 * B valid bits (LSB-first within each byte, endian-aware across bytes).
   function Format_Packed_Word_Mask
     (Ctx  : Context;
      B    : Natural;
      SLen : Integer_64) return String
   is
      Bits : constant Natural := Natural (SLen);
      RemB : constant Natural := Bits mod 8;
      Tail : constant Unsigned_64 := Shift_Left (U64_One, RemB) - U64_One;
      M    : Unsigned_64 := U64_Zero;
   begin
      if not Target_Is_Big_Endian (Ctx) or else B = 1 then
         M := Shift_Left (U64_One, Bits) - U64_One;
         return Img (Long_Integer (To_I64 (M)));
      end if;
      for K in 1 .. B - 1 loop
         M := Bit_Or (Shift_Left (M, 8), To_U64 (255));
      end loop;
      M := Bit_Or (Shift_Left (M, 8), Tail);
      declare
         Hex : constant String := "0123456789abcdef";
         Res : String (1 .. 2 + 2 * B);
         V   : Unsigned_64 := M;
      begin
         Res (1) := '0';
         Res (2) := 'x';
         for P in reverse 3 .. Res'Last loop
            Res (P) := Hex (Integer (To_I64 (Bit_And (V, To_U64 (15)))) + 1);
            V := Shift_Right (V, 4);
         end loop;
         return Res;
      end;
   end Format_Packed_Word_Mask;

   -- 1D Boolean array logical ops (AND=0, OR=1, XOR=2, unary NOT=3)
   function Emit_Bool_Array_Logic_Op
     (Ctx      : Context;
      Op_Pos   : Integer;
      L        : Expr_Val;
      R_V      : Expr_Val;
      Is_Unary : Boolean;
      Res_Type : TREE) return Expr_Val
   is
      Res            : Expr_Val;
      F1, L1         : Unbounded_String;
      Buf            : Unbounded_String;
      BT             : constant TREE := Subst_Base_Type (Ctx, L.Ada_Type);
      LTI            : constant Type_Info := Get_Type_Info (Ctx, L.Ada_Type);
      RTI_B          : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
      Is_Bit_P       : constant Boolean := LTI.Is_Bit_Packed or else RTI_B.Is_Bit_Packed;
      Chunk_W        : constant Natural := Target_Chunk_Bytes (Ctx);
      CompT          : TREE := CONST_VOID;
      ETI            : Type_Info;
      EP_U           : Unbounded_String := To_Unbounded_String ("i8");
      EAl            : Natural := 1;
      ESz            : Natural := 1;
      Comp_Full_Bool : Boolean := False;

      procedure Emit_Word_Logic_At
        (WT       : String;
         LPtr     : String;
         RPtr     : String;
         DPtr     : String;
         LAl      : Natural;
         RAl      : Natural;
         DAl      : Natural;
         Not_Mask : String := "-1";
         MaskS    : String := "")
      is
         B1 : constant String := Next_Reg (Ctx.E, "blv1");
         BO : constant String := Next_Reg (Ctx.E, "blbo");
         Fin : Unbounded_String;
      begin
         Emit_Inst (Ctx.E, B1 & " = load." & WT & " " & LPtr & ", align " & Img (LAl));
         if Is_Unary then
            Emit_Inst (Ctx.E, BO & " = xor." & WT & " " & B1 & ", " & Not_Mask);
         else
            declare
               B2   : constant String := Next_Reg (Ctx.E, "blv2");
               BOpc : constant String :=
                 Sel_Str (Op_Pos = 0, "and." & WT, Sel_Str (Op_Pos = 1, "or." & WT, "xor." & WT));
            begin
               Emit_Inst (Ctx.E, B2 & " = load." & WT & " " & RPtr & ", align " & Img (RAl));
               Emit_Inst (Ctx.E, BO & " = " & BOpc & " " & B1 & ", " & B2);
            end;
         end if;
         if MaskS'Length > 0 then
            declare
               BM : constant String := Next_Reg (Ctx.E, "blmk");
            begin
               Emit_Inst (Ctx.E, BM & " = and." & WT & " " & BO & ", " & MaskS);
               Fin := To_Unbounded_String (BM);
            end;
         else
            Fin := To_Unbounded_String (BO);
         end if;
         Emit_Inst (Ctx.E, "store." & WT & " " & To_String (Fin) & ", " & DPtr & ", align " & Img (DAl));
      end Emit_Word_Logic_At;

      procedure Logic_Iter (C : Context; IR : String) is
         BO : constant String := Next_Reg (C.E, "abo");
         EP : constant String := To_String (EP_U);
      begin
         if Is_Bit_P then
            declare
               LV_B : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (C, L, IR);
            begin
               if Is_Unary then
                  Emit_Inst (C.E, BO & " = xor.i8 " & LV_B & ", 1");
               else
                  declare
                     RV_B : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (C, R_V, IR);
                     BOpc : constant String :=
                       Sel_Str (Op_Pos = 0, "and.i8", Sel_Str (Op_Pos = 1, "or.i8", "xor.i8"));
                  begin
                     Emit_Inst (C.E, BO & " = " & BOpc & " " & LV_B & ", " & RV_B);
                  end;
               end if;
               if not Comp_Full_Bool and then not Is_Void_Tree (CompT) then
                  Emit_Range_Check (C, BO, "i8", CompT);
               end if;
               Emit_Bit_Store (C, To_String (Buf), IR, BO);
            end;
         else
            declare
               Idx_P : Unbounded_String;
               Off_P : constant String := Next_Reg (C.E, "aof");
               Q1    : constant String := Next_Reg (C.E, "aq1");
               QD    : constant String := Next_Reg (C.E, "aqd");
               B1    : constant String := Next_Reg (C.E, "ab1");
               PTy   : constant String := Sel_Str (Target_Ptr_Bytes (C) <= 4, "iptr", "i64");
            begin
               if PTy = "iptr" then
                  declare
                     IP : constant String := Next_Reg (C.E, "aip");
                  begin
                     Emit_Inst (C.E, IP & " = icvt_u.iptr " & IR);
                     Idx_P := To_Unbounded_String (IP);
                  end;
               else
                  Idx_P := To_Unbounded_String (IR);
               end if;
               Emit_Inst (C.E, Off_P & " = mul." & PTy & " " & To_String (Idx_P) & ", " & Img (ESz));
               Emit_Inst (C.E, Q1 & " = ptr_add." & PTy & " " & To_String (L.Reg) & ", " & Off_P & " [inbounds]");
               Emit_Inst (C.E, QD & " = ptr_add." & PTy & " " & To_String (Buf) & ", " & Off_P & " [inbounds]");
               Emit_Inst (C.E, B1 & " = load." & EP & " " & Q1 & ", align " & Img (Effective_Align (EAl, L.Align)));
               declare
                  D1 : constant String := Emit_Mem_Decode_Scalar (C, B1, EP, CompT);
               begin
                  if Is_Unary then
                     Emit_Inst (C.E, BO & " = xor." & EP & " " & D1 & ", 1");
                  else
                     declare
                        Q2   : constant String := Next_Reg (C.E, "aq2");
                        B2   : constant String := Next_Reg (C.E, "ab2");
                        D2   : Unbounded_String;
                        BOpc : constant String :=
                          Sel_Str (Op_Pos = 0, "and." & EP, Sel_Str (Op_Pos = 1, "or." & EP, "xor." & EP));
                     begin
                        Emit_Inst (C.E, Q2 & " = ptr_add." & PTy & " " & To_String (R_V.Reg) & ", " & Off_P & " [inbounds]");
                        Emit_Inst (C.E, B2 & " = load." & EP & " " & Q2 & ", align " & Img (Effective_Align (EAl, R_V.Align)));
                        D2 := To_Unbounded_String (Emit_Mem_Decode_Scalar (C, B2, EP, CompT));
                        Emit_Inst (C.E, BO & " = " & BOpc & " " & D1 & ", " & To_String (D2));
                     end;
                  end if;
               end;
               if not Comp_Full_Bool and then not Is_Void_Tree (CompT) then
                  Emit_Range_Check (C, BO, EP, CompT);
               end if;
               declare
                  Enc_BO : constant String := Emit_Mem_Encode_Scalar (C, BO, EP, CompT);
               begin
                  Emit_Inst (C.E, "store." & EP & " " & Enc_BO & ", " & QD & ", align " & Img (EAl));
               end;
            end;
         end if;
      end Logic_Iter;

      procedure Run_Logic_Loop is new Emit_Counted_I64_Loop (On_Iter => Logic_Iter);
   begin
      if not Is_Void_Tree (BT) and then (KIND (BT) = DN_ARRAY or else KIND (BT) = DN_CONSTRAINED_ARRAY) then
         CompT := Subst_Tree (Ctx, D (SM_COMP_TYPE, BT));
      end if;
      ETI := Get_Type_Info (Ctx, CompT);
      if not Is_Void_Tree (CompT) then
         EP_U := ETI.Pir_Type;
         if not Is_Bit_P then
            EAl := Max_Nat (1, ETI.Align);
         end if;
         ESz := Max_Nat (1, ETI.Byte_Size);
      end if;
      Get_Array_Dim_Bounds (Ctx, L, 1, F1, L1);
      declare
         Len1           : constant String := Emit_Dim_Len_I64 (Ctx, To_String (F1), To_String (L1));
         Byte_Aligned   : Boolean := False;
         Unpacked_Fast  : Boolean := False;
         Use_Stack_Buf  : Boolean := False;
         Has_Static_Len : Boolean := False;
         SLen           : Integer_64 := 0;
         Static_Bytes   : Natural := 0;
         Buf_Al         : Natural := EAl;
         PByt_U         : Unbounded_String;
      begin
         Comp_Full_Bool := not Ctx.Enable_Checks or else Is_Void_Tree (CompT);
         if not Comp_Full_Bool then
            declare
               CS     : Boolean;
               CF, CL : Integer_64;
            begin
               Get_Discrete_Bounds_Ctx (Ctx, CompT, CS, CF, CL);
               if CS and then CF = 0 and then CL = 1
                 and then (Is_Bit_P or else Is_Void_Tree (Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, CompT)))
               then
                  Comp_Full_Bool := True;
               end if;
            end;
         end if;
         Byte_Aligned :=
           Is_Bit_P and then Comp_Full_Bool
           and then Length (L.Bit_Idx_Reg) = 0
           and then (Is_Unary or else Length (R_V.Bit_Idx_Reg) = 0);
         Unpacked_Fast :=
           not Is_Bit_P and then ESz = 1 and then To_String (EP_U) = "i8"
           and then Comp_Full_Bool
           and then (Is_Void_Tree (CompT) or else Is_Void_Tree (Cg_Expr_Composite.Find_Enum_Rep_Type (Ctx, CompT)));
         declare
            Ok1, Ok2 : Boolean := False;
            FV, LV   : Integer_64 := 0;

            procedure Parse_Const_I64 (S : String; Ok : out Boolean; Val : out Integer_64) is
               Neg : Boolean := False;
               Idx : Integer := S'First;
               Acc : Integer_64 := 0;
            begin
               Ok  := False;
               Val := 0;
               if S'Length = 0 then
                  return;
               end if;
               if S (Idx) = '-' then
                  Neg := True;
                  Idx := Idx + 1;
                  if Idx > S'Last then
                     return;
                  end if;
               end if;
               if S'Last - Idx + 1 > 15 then
                  return;
               end if;
               for K in Idx .. S'Last loop
                  if S (K) < '0' or else S (K) > '9' then
                     return;
                  end if;
                  Acc := Acc * 10 + Integer_64 (Character'Pos (S (K)) - Character'Pos ('0'));
               end loop;
               if Neg then
                  Val := -Acc;
               else
                  Val := Acc;
               end if;
               Ok := True;
            end Parse_Const_I64;
         begin
            if L.Has_Static_Len1 then
               Has_Static_Len := True;
               SLen := L.Static_Len1;
            elsif LTI.Kind = TK_Constrained_Array and then not LTI.Is_Dynamic
              and then LTI.NDims = 1 and then LTI.Dims (1).Is_Static
            then
               Has_Static_Len := True;
               if LTI.Dims (1).Last >= LTI.Dims (1).First then
                  SLen := LTI.Dims (1).Last - LTI.Dims (1).First + 1;
               end if;
            elsif not Is_Unary and then R_V.Has_Static_Len1 then
               Has_Static_Len := True;
               SLen := R_V.Static_Len1;
            elsif RTI_B.Kind = TK_Constrained_Array and then not RTI_B.Is_Dynamic
              and then RTI_B.NDims = 1 and then RTI_B.Dims (1).Is_Static
            then
               Has_Static_Len := True;
               if RTI_B.Dims (1).Last >= RTI_B.Dims (1).First then
                  SLen := RTI_B.Dims (1).Last - RTI_B.Dims (1).First + 1;
               end if;
            else
               if not Is_Unary then
                  declare
                     R_TI : constant Type_Info := Get_Type_Info (Ctx, R_V.Ada_Type);
                  begin
                     if R_TI.Kind = TK_Constrained_Array and then not R_TI.Is_Dynamic
                       and then R_TI.NDims = 1 and then R_TI.Dims (1).Is_Static
                     then
                        Has_Static_Len := True;
                        if R_TI.Dims (1).Last >= R_TI.Dims (1).First then
                           SLen := R_TI.Dims (1).Last - R_TI.Dims (1).First + 1;
                        end if;
                     end if;
                  end;
               end if;
               if not Has_Static_Len then
                  Parse_Const_I64 (To_String (F1), Ok1, FV);
                  Parse_Const_I64 (To_String (L1), Ok2, LV);
                  if Ok1 and then Ok2 then
                     Has_Static_Len := True;
                     if LV >= FV then
                        SLen := LV - FV + 1;
                     end if;
                  end if;
               end if;
            end if;
            if Has_Static_Len then
               declare
                  SB : Integer_64 := 0;
               begin
                  if Is_Bit_P then
                     SB := (SLen + 7) / 8;
                  else
                     SB := SLen * Integer_64 (ESz);
                  end if;
                  if SB <= 0 then
                     SB := 1;
                  end if;
                  if SB <= Integer_64 (Array_Stack_Buf_Limit (Ctx)) then
                     Use_Stack_Buf := True;
                     Static_Bytes  := Natural (SB);
                  end if;
               end;
            end if;
         end;
         if not Is_Unary then
            declare
               F2, L2 : Unbounded_String;
            begin
               Get_Array_Dim_Bounds (Ctx, R_V, 1, F2, L2);
               declare
                  Len2 : constant String := Emit_Dim_Len_I64 (Ctx, To_String (F2), To_String (L2));
                  Lne  : constant String := Next_Reg (Ctx.E, "alne");
               begin
                  if Ctx.Enable_Checks then
                     Emit_Inst (Ctx.E, Lne & " = cmp_ne.i64 " & Len1 & ", " & Len2);
                     Emit_Check_Fail_If (Ctx, Lne);
                  end if;
               end;
            end;
         end if;
         if Is_Bit_P then
            declare
               PByt : constant String := Emit_Packed_Byte_Size (Ctx, Len1);
            begin
               PByt_U := To_Unbounded_String (PByt);
               if Use_Stack_Buf then
                  Buf := To_Unbounded_String (Next_Reg (Ctx.E, "abuf"));
                  if Byte_Aligned and then Has_Static_Len and then SLen > 0
                    and then (Static_Bytes = 1
                              or else (Static_Bytes = 2 and then Chunk_W >= 2)
                              or else (Static_Bytes = 4 and then Chunk_W >= 4)
                              or else (Static_Bytes = 8 and then Chunk_W >= 8))
                  then
                     Buf_Al := Target_Scalar_Align (Ctx, Static_Bytes);
                     Emit_Entry_Alloca
                       (Ctx.E, To_String (Buf) & " = alloca " & Word_Pir_Ty (Static_Bytes) & ", align " & Img (Buf_Al));
                  else
                     if Byte_Aligned and then Static_Bytes >= Chunk_W then
                        Buf_Al := Target_Scalar_Align (Ctx, Chunk_W);
                     else
                        Buf_Al := 1;
                     end if;
                     Emit_Entry_Alloca
                       (Ctx.E, To_String (Buf) & " = alloca array(" & Img (Static_Bytes) & ", i8), align " & Img (Buf_Al));
                  end if;
                  if not Byte_Aligned then
                     Emit_Inst (Ctx.E, "memset " & To_String (Buf) & ", 0, " & Img (Static_Bytes) & ", align 1");
                  end if;
               else
                  declare
                     AlB : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, PByt, 1, "abp");
                  begin
                     Buf_Al := 1;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", 1", "ptr", Buf);
                     if not Byte_Aligned then
                        Emit_Inst (Ctx.E, "memset " & To_String (Buf) & ", 0, " & AlB & ", align 1");
                     end if;
                  end;
               end if;
            end;
         else
            if Use_Stack_Buf then
               Buf := To_Unbounded_String (Next_Reg (Ctx.E, "abuf"));
               if Unpacked_Fast and then Static_Bytes >= Chunk_W then
                  Buf_Al := Target_Scalar_Align (Ctx, Chunk_W);
               else
                  Buf_Al := EAl;
               end if;
               Emit_Entry_Alloca
                 (Ctx.E, To_String (Buf) & " = alloca array(" & Img (Static_Bytes) & ", i8), align " & Img (Buf_Al));
            else
               declare
                  B_R : constant String := Next_Reg (Ctx.E, "aby");
               begin
                  Emit_Inst (Ctx.E, B_R & " = mul.i64 " & Len1 & ", " & Img (ESz));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", B_R & ", " & Img (EAl), "ptr", Buf);
               end;
            end if;
         end if;
         if Byte_Aligned or else Unpacked_Fast then
            if Has_Static_Len and then SLen = 0 then
               null;
            elsif Has_Static_Len
              and then (Static_Bytes = 1
                        or else (Static_Bytes = 2 and then Chunk_W >= 2)
                        or else (Static_Bytes = 4 and then Chunk_W >= 4)
                        or else (Static_Bytes = 8 and then Chunk_W >= 8))
            then
               -- Fast path: single target-width word load/op/store (i8/i16/i32/i64 <= Chunk_W)
               declare
                  B    : constant Natural := Static_Bytes;
                  WT   : constant String := Word_Pir_Ty (B);
                  LAl  : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, B), Max_Nat (1, L.Align));
                  RAl  : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, B), Max_Nat (1, R_V.Align));
                  DAl  : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, B), Max_Nat (1, Buf_Al));
                  RPtr : constant String := Sel_Str (Is_Unary, "", To_String (R_V.Reg));
                  NMask : constant String := Sel_Str (Byte_Aligned, "-1", Unpacked_Bool_Not_Mask (B));
               begin
                  if Byte_Aligned and then SLen < Integer_64 (B * 8) then
                     Emit_Word_Logic_At (WT, To_String (L.Reg), RPtr, To_String (Buf), LAl, RAl, DAl,
                       Not_Mask => NMask,
                       MaskS    => Format_Packed_Word_Mask (Ctx, B, SLen));
                  else
                     Emit_Word_Logic_At (WT, To_String (L.Reg), RPtr, To_String (Buf), LAl, RAl, DAl,
                       Not_Mask => NMask);
                  end if;
               end;
            else
               -- General word-chunked loop (Chunk_W = 1/2/4/8) + byte tail + trailing-bit mask (bit-packed only)
               declare
                  W        : constant Natural := Chunk_W;
                  WT       : constant String := Word_Pir_Ty (W);
                  LAl      : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, W), Max_Nat (1, L.Align));
                  RAl      : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, W), Max_Nat (1, R_V.Align));
                  DAl      : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, W), Max_Nat (1, Buf_Al));
                  NMask_W  : constant String := Sel_Str (Byte_Aligned, "-1", Unpacked_Bool_Not_Mask (W));
                  NMask_B  : constant String := Sel_Str (Byte_Aligned, "-1", "1");
                  Tot_P    : Unbounded_String;
                  Lim_P    : Unbounded_String;
                  Need_W   : Boolean := W > 1;
                  Need_T   : Boolean := True;
               begin
                  if Has_Static_Len then
                     declare
                        SB : constant Natural := Natural (Sel_Int (Byte_Aligned, Integer ((SLen + 7) / 8), Integer (SLen)));
                        WL : constant Natural := (SB / W) * W;
                     begin
                        Tot_P  := To_Unbounded_String (Img (SB));
                        if W > 1 then
                           Lim_P  := To_Unbounded_String (Img (WL));
                           Need_W := WL > 0;
                           Need_T := (SB mod W) /= 0;
                        else
                           Lim_P  := To_Unbounded_String ("0");
                           Need_W := False;
                           Need_T := SB > 0;
                        end if;
                     end;
                  else
                     declare
                        Byte_Len_I64 : constant String := Sel_Str (Byte_Aligned, To_String (PByt_U), Len1);
                        TP           : constant String := Next_Reg (Ctx.E, "bltp");
                     begin
                        Emit_Inst (Ctx.E, TP & " = icvt_u.iptr " & Byte_Len_I64);
                        Tot_P := To_Unbounded_String (TP);
                        if W > 1 then
                           declare
                              LP : constant String := Next_Reg (Ctx.E, "bllp");
                           begin
                              Emit_Inst (Ctx.E, LP & " = and.iptr " & TP & ", " & Img (-Integer (W)));
                              Lim_P := To_Unbounded_String (LP);
                           end;
                        else
                           Lim_P  := To_Unbounded_String ("0");
                           Need_W := False;
                        end if;
                     end;
                  end if;

                  if Need_W then
                     declare
                        LH  : constant String := Next_Label (Ctx.E, "blw_h");
                        LB  : constant String := Next_Label (Ctx.E, "blw_b");
                        LE  : constant String := Next_Label (Ctx.E, "blw_e");
                        Off : constant String := Next_Reg (Ctx.E, "blwo");
                        Cnd : constant String := Next_Reg (Ctx.E, "blwc");
                        Nx  : constant String := Next_Reg (Ctx.E, "blwn");
                        Q1  : constant String := Next_Reg (Ctx.E, "blwq1");
                        QD  : constant String := Next_Reg (Ctx.E, "blwqd");
                        Q2  : Unbounded_String;
                     begin
                        Emit_Term (Ctx.E, "jmp " & LH & "(0)");
                        Emit_Label (Ctx.E, LH, Off & ": iptr");
                        Emit_Inst (Ctx.E, Cnd & " = cmp_lt_u.iptr " & Off & ", " & To_String (Lim_P));
                        Emit_Term (Ctx.E, "br " & Cnd & ", " & LB & ", " & LE);
                        Emit_Label (Ctx.E, LB);
                        Emit_Inst (Ctx.E, Q1 & " = ptr_add.iptr " & To_String (L.Reg) & ", " & Off & " [inbounds]");
                        Emit_Inst (Ctx.E, QD & " = ptr_add.iptr " & To_String (Buf) & ", " & Off & " [inbounds]");
                        if not Is_Unary then
                           declare
                              R2 : constant String := Next_Reg (Ctx.E, "blwq2");
                           begin
                              Emit_Inst (Ctx.E, R2 & " = ptr_add.iptr " & To_String (R_V.Reg) & ", " & Off & " [inbounds]");
                              Q2 := To_Unbounded_String (R2);
                           end;
                        end if;
                        Emit_Word_Logic_At (WT, Q1, To_String (Q2), QD, LAl, RAl, DAl, Not_Mask => NMask_W);
                        Emit_Inst (Ctx.E, Nx & " = add.iptr " & Off & ", " & Img (W));
                        Emit_Term (Ctx.E, "jmp " & LH & "(" & Nx & ")");
                        Emit_Label (Ctx.E, LE);
                     end;
                  end if;

                  if Need_T then
                     declare
                        LH  : constant String := Next_Label (Ctx.E, "blb_h");
                        LB  : constant String := Next_Label (Ctx.E, "blb_b");
                        LE  : constant String := Next_Label (Ctx.E, "blb_e");
                        Off : constant String := Next_Reg (Ctx.E, "blbo");
                        Cnd : constant String := Next_Reg (Ctx.E, "blbc");
                        Nx  : constant String := Next_Reg (Ctx.E, "blbn");
                        Q1  : constant String := Next_Reg (Ctx.E, "blbq1");
                        QD  : constant String := Next_Reg (Ctx.E, "blbqd");
                        Q2  : Unbounded_String;
                     begin
                        Emit_Term (Ctx.E, "jmp " & LH & "(" & To_String (Lim_P) & ")");
                        Emit_Label (Ctx.E, LH, Off & ": iptr");
                        Emit_Inst (Ctx.E, Cnd & " = cmp_lt_u.iptr " & Off & ", " & To_String (Tot_P));
                        Emit_Term (Ctx.E, "br " & Cnd & ", " & LB & ", " & LE);
                        Emit_Label (Ctx.E, LB);
                        Emit_Inst (Ctx.E, Q1 & " = ptr_add.iptr " & To_String (L.Reg) & ", " & Off & " [inbounds]");
                        Emit_Inst (Ctx.E, QD & " = ptr_add.iptr " & To_String (Buf) & ", " & Off & " [inbounds]");
                        if not Is_Unary then
                           declare
                              R2 : constant String := Next_Reg (Ctx.E, "blbq2");
                           begin
                              Emit_Inst (Ctx.E, R2 & " = ptr_add.iptr " & To_String (R_V.Reg) & ", " & Off & " [inbounds]");
                              Q2 := To_Unbounded_String (R2);
                           end;
                        end if;
                        Emit_Word_Logic_At ("i8", Q1, To_String (Q2), QD, 1, 1, 1, Not_Mask => NMask_B);
                        Emit_Inst (Ctx.E, Nx & " = add.iptr " & Off & ", 1");
                        Emit_Term (Ctx.E, "jmp " & LH & "(" & Nx & ")");
                        Emit_Label (Ctx.E, LE);
                     end;
                  end if;

                  if Byte_Aligned then
                  if Has_Static_Len then
                     if (SLen mod 8) /= 0 then
                        declare
                           SB   : constant Natural := Natural ((SLen + 7) / 8);
                           RemB : constant Natural := Natural (SLen mod 8);
                           Msk  : constant Natural := Natural (To_I64 (Shift_Left (U64_One, RemB) - U64_One));
                           LP   : constant String := Next_Reg (Ctx.E, "bllp");
                           LV   : constant String := Next_Reg (Ctx.E, "bllv");
                           MV   : constant String := Next_Reg (Ctx.E, "blmv");
                        begin
                           Emit_Inst (Ctx.E, LP & " = ptr_add.iptr " & To_String (Buf) & ", " & Img (SB - 1) & " [inbounds]");
                           Emit_Inst (Ctx.E, LV & " = load.i8 " & LP & ", align 1");
                           Emit_Inst (Ctx.E, MV & " = and.i8 " & LV & ", " & Img (Msk));
                           Emit_Inst (Ctx.E, "store.i8 " & MV & ", " & LP & ", align 1");
                        end;
                     end if;
                  else
                     declare
                        RemB : constant String := Next_Reg (Ctx.E, "blrm");
                        HasT : constant String := Next_Reg (Ctx.E, "blht");
                        LT   : constant String := Next_Label (Ctx.E, "blt");
                        LE   : constant String := Next_Label (Ctx.E, "ble");
                     begin
                        Emit_Inst (Ctx.E, RemB & " = and.i64 " & Len1 & ", 7");
                        Emit_Inst (Ctx.E, HasT & " = cmp_ne.i64 " & RemB & ", 0");
                        Emit_Term (Ctx.E, "br " & HasT & ", " & LT & ", " & LE);
                        Emit_Label (Ctx.E, LT);
                        declare
                           LI  : constant String := Next_Reg (Ctx.E, "blli");
                           LP  : constant String := Next_Reg (Ctx.E, "bllp");
                           LV  : constant String := Next_Reg (Ctx.E, "bllv");
                           R8  : constant String := Next_Reg (Ctx.E, "blr8");
                           S1  : constant String := Next_Reg (Ctx.E, "bls1");
                           Mk  : constant String := Next_Reg (Ctx.E, "blmk");
                           MV  : constant String := Next_Reg (Ctx.E, "blmv");
                        begin
                           Emit_Inst (Ctx.E, LI & " = sub.iptr " & To_String (Tot_P) & ", 1");
                           Emit_Inst (Ctx.E, LP & " = ptr_add.iptr " & To_String (Buf) & ", " & LI & " [inbounds]");
                           Emit_Inst (Ctx.E, LV & " = load.i8 " & LP & ", align 1");
                           Emit_Inst (Ctx.E, R8 & " = trunc.i8 " & RemB);
                           Emit_Inst (Ctx.E, S1 & " = shl.i8 1, " & R8);
                           Emit_Inst (Ctx.E, Mk & " = sub.i8 " & S1 & ", 1");
                           Emit_Inst (Ctx.E, MV & " = and.i8 " & LV & ", " & Mk);
                           Emit_Inst (Ctx.E, "store.i8 " & MV & ", " & LP & ", align 1");
                        end;
                        Emit_Term (Ctx.E, "jmp " & LE);
                        Emit_Label (Ctx.E, LE);
                     end;
                  end if;
                  end if;
               end;
            end if;
         else
            Run_Logic_Loop (Ctx, Len1, "al");
         end if;
         Res.Kind            := EK_Slice;
         Res.Reg             := Buf;
         Res.Pir_Type        := To_Unbounded_String ("ptr");
         Res.Ada_Type        := Res_Type;
         Res.Align           := Buf_Al;
         Res.NDims           := 1;
         Res.First_Regs (1)  := F1;
         Res.Last_Regs (1)   := L1;
         Res.Is_Bit_Packed   := Is_Bit_P;
         Res.Has_Static_Len1 := Has_Static_Len;
         Res.Static_Len1     := SLen;
         Res.Is_Fresh_Tmp    := True;
         return Res;
      end;
   end Emit_Bool_Array_Logic_Op;

   -- Unary operators (3:not, 4:u+, 5:u-, 6:abs)
   function Emit_Unary_Op
     (Ctx      : Context;
      Op_Pos   : Integer;
      A1_N     : TREE;
      Res_Type : TREE) return Expr_Val
   is
      RTI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
      V   : constant Expr_Val := Emit_Expr (Ctx, A1_N, Res_Type);
      PT  : constant String := To_String (V.Pir_Type);
      Res : Expr_Val;
   begin
      if Op_Pos = 3 and then Is_Array_Type (V.Ada_Type) then
         return Emit_Bool_Array_Logic_Op (Ctx, Op_Pos, V, V, Is_Unary => True, Res_Type => Res_Type);
      end if;
      Res.Kind     := EK_Scalar;
      Res.Ada_Type := Res_Type;
      Res.Pir_Type := V.Pir_Type;
      Res.Align    := RTI.Align;
      if Op_Pos = 3 then -- NOT
         declare
            R : constant String := Next_Reg (Ctx.E, "u");
         begin
            Emit_Inst (Ctx.E, R & " = xor." & PT & " " & To_String (V.Reg) & ", 1");
            Res.Reg := To_Unbounded_String (R);
         end;
      elsif Op_Pos = 4 then -- unary +
         Res.Reg := V.Reg;
      elsif Op_Pos = 5 then -- unary -
         declare
            R : constant String := Next_Reg (Ctx.E, "u");
         begin
            if PT = "f32" or else PT = "f64" then
               Emit_Inst (Ctx.E, R & " = fneg." & PT & " " & To_String (V.Reg));
               Res.Reg := To_Unbounded_String (R);
            else
               -- P3-1.3 / P5-R1: perform integer unary minus in T'Base signed width (i8/i16/i32 -> i16/i32/i64)
               declare
                  W_PT_U   : Unbounded_String := To_Unbounded_String (PT);
                  VR_W     : Unbounded_String := V.Reg;
                  UnsV     : constant Boolean := Is_Unsigned_Scalar (V.Ada_Type, PT);
               begin
                  if Is_Integer_Type (V.Ada_Type) or else Is_Fixed_Type (V.Ada_Type) then
                     W_PT_U := To_Unbounded_String (Widen_Int_Arith_Type (Ctx, PT, V.Ada_Type));
                  end if;
                  declare
                     W_PT_Str : constant String := To_String (W_PT_U);
                  begin
                     if W_PT_Str /= PT then
                        VR_W := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V.Reg), PT, W_PT_Str, Is_Unsigned => UnsV));
                     end if;
                     if Ctx.Enable_Checks then
                        declare
                           Ovf : constant String := Next_Reg (Ctx.E, "ov");
                        begin
                           Emit_Inst (Ctx.E, R & ", " & Ovf & " = sub_ovf_s." & W_PT_Str & " 0, " & To_String (VR_W));
                           Emit_Check_Fail_If (Ctx, Ovf);
                        end;
                     else
                        Emit_Inst (Ctx.E, R & " = sub." & W_PT_Str & " 0, " & To_String (VR_W) & " [unsafe_s]");
                     end if;
                     Res.Reg      := To_Unbounded_String (R);
                     Res.Pir_Type := W_PT_U;
                  end;
               end;
            end if;
         end;
      elsif Op_Pos = 6 then -- ABS
         declare
            R : constant String := Next_Reg (Ctx.E, "u");
         begin
            if PT = "f32" or else PT = "f64" then
               Emit_Inst (Ctx.E, R & " = fabs." & PT & " " & To_String (V.Reg));
               Res.Reg := To_Unbounded_String (R);
            else
               declare
                  W_PT_U   : Unbounded_String := To_Unbounded_String (PT);
                  VR_W     : Unbounded_String := V.Reg;
                  UnsV     : constant Boolean := Is_Unsigned_Scalar (V.Ada_Type, PT);
               begin
                  if Is_Integer_Type (V.Ada_Type) or else Is_Fixed_Type (V.Ada_Type) then
                     W_PT_U := To_Unbounded_String (Widen_Int_Arith_Type (Ctx, PT, V.Ada_Type));
                  end if;
                  declare
                     W_PT_Str : constant String := To_String (W_PT_U);
                  begin
                     if W_PT_Str /= PT then
                        VR_W := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (V.Reg), PT, W_PT_Str, Is_Unsigned => UnsV));
                     end if;
                     if Ctx.Enable_Checks then
                        declare
                           Is_Min : constant String := Next_Reg (Ctx.E, "amin");
                        begin
                           Emit_Inst (Ctx.E, Is_Min & " = cmp_eq." & W_PT_Str & " " & To_String (VR_W) & ", " &
                             Img (Cg_Expr_Scalar.Min_Signed_For_Pir (W_PT_Str)));
                           Emit_Check_Fail_If (Ctx, Is_Min);
                        end;
                     end if;
                     declare
                        Neg : constant String := Next_Reg (Ctx.E, "an");
                        Cnd : constant String := Next_Reg (Ctx.E, "ac");
                     begin
                        Emit_Inst (Ctx.E, Neg & " = sub." & W_PT_Str & " 0, " & To_String (VR_W));
                        Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s." & W_PT_Str & " " & To_String (VR_W) & ", 0");
                        Emit_Inst (Ctx.E, R & " = select." & W_PT_Str & " " & Cnd & ", " & Neg & ", " & To_String (VR_W));
                        Res.Reg      := To_Unbounded_String (R);
                        Res.Pir_Type := W_PT_U;
                     end;
                  end;
               end;
            end if;
         end;
      end if;
      return Res;
   end Emit_Unary_Op;

   -- String/Array concatenation (& = 19)
   function Emit_Concat_Op
     (Ctx      : Context;
      A1_N     : TREE;
      A2_N     : TREE;
      Res_Type : TREE) return Expr_Val
   is
      BT        : constant TREE := Subst_Base_Type (Ctx, Res_Type);
      BTI       : constant Type_Info := Get_Type_Info (Ctx, BT);
      Comp_T    : constant TREE := Subst_Tree (Ctx, D (SM_COMP_TYPE, BT));
      E1_T      : constant TREE := Safe_Exp_Type (Ctx, A1_N);
      E2_T      : constant TREE := Safe_Exp_Type (Ctx, A2_N);
      L_Is_Elem : constant Boolean :=
        (not Is_Void_Tree (E1_T) and then Tree_Key (Subst_Base_Type (Ctx, E1_T)) /= Tree_Key (BT));
      R_Is_Elem : constant Boolean :=
        (not Is_Void_Tree (E2_T) and then Tree_Key (Subst_Base_Type (Ctx, E2_T)) /= Tree_Key (BT));
      L         : Expr_Val;
      R_V       : Expr_Val;
      ETI       : constant Type_Info := Get_Type_Info (Ctx, Comp_T);
      Is_DE     : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
      EAl       : constant Natural := Elem_Storage_Align (Ctx, ETI);
      ESz       : constant Natural := Elem_Storage_Size (Ctx, ETI);
      L_Len, R_Len : Unbounded_String;
      L_Ptr, R_Ptr : Unbounded_String;
      Res       : Expr_Val;

      procedure Stage_Concat_Operand
        (Op_Val  : Expr_Val;
         Is_Elem : Boolean;
         Out_Ptr : out Unbounded_String;
         Out_Len : out Unbounded_String)
      is
      begin
         if Is_Elem then
            declare
               One : constant String := Next_Reg (Ctx.E, "c1");
            begin
               Emit_Inst (Ctx.E, One & " = const.i64 1");
               Out_Len := To_Unbounded_String (One);
               if Op_Val.Kind = EK_Scalar then
                  declare
                     Tmp : constant String := Next_Reg (Ctx.E, "ce");
                     SV  : constant String :=
                       Emit_Typed_Scalar_Convert (Ctx, To_String (Op_Val.Reg), Op_Val.Ada_Type, To_String (Op_Val.Pir_Type),
                         Comp_T, To_String (ETI.Pir_Type), Check_Range => True);
                  begin
                     Emit_Discriminant_Check (Ctx, SV, Comp_T, Is_Access => True);
                     if BTI.Is_Bit_Packed then
                        -- Store logical unencoded bit (i8) for bit-packed Boolean arrays (LRM 4.5.3, 13.3)
                        declare
                           B8 : constant String := Emit_Int_Convert (Ctx, SV, To_String (ETI.Pir_Type), "i8");
                        begin
                           Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca i8, align 1");
                           Emit_Inst (Ctx.E, "store.i8 " & B8 & ", " & Tmp & ", align 1");
                        end;
                     else
                        Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & To_String (ETI.Pir_Type) & ", align " & Img (EAl));
                        Cg_Expr_Scalar.Emit_Store_Scalar_Encoded (Ctx, SV, To_String (ETI.Pir_Type), Comp_T, Tmp, EAl);
                     end if;
                     Out_Ptr := To_Unbounded_String (Tmp);
                  end;
               else
                  declare
                     Src_E : Expr_Val := Op_Val;
                  begin
                     if Src_E.Is_Bit_Packed and then Length (Src_E.Bit_Idx_Reg) > 0 then
                        Src_E := Emit_Materialize_Bit_Slice (Ctx, Src_E);
                     end if;
                     if Is_DE then
                        declare
                           TmpD   : constant String := Next_Reg (Ctx.E, "ced");
                           Firsts : Str_Array_4;
                           Lasts  : Str_Array_4;
                           ND_E   : constant Natural := Max_Nat (1, Min_Nat (ETI.NDims, Max_Array_Dims));
                           Desc_E : constant String := Get_Arr_Desc_Type (Ctx, ND_E);
                        begin
                           for D_I in 1 .. ND_E loop
                              Emit_Index_Bounds (Ctx, ETI.Dims (D_I).Idx_Type, Firsts (D_I), Lasts (D_I));
                           end loop;
                           Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Comp_T, ETI, Src_E,
                             Dst_Firsts => Firsts, Dst_Lasts => Lasts);
                           Emit_Entry_Alloca (Ctx.E, TmpD & " = alloca " & Desc_E & ", align " & Al_Arr_Desc (Ctx));
                           Emit_Store_Arr_Desc (Ctx, TmpD, To_String (Src_E.Reg), Firsts, Lasts, ND_E, Desc_Ty => Desc_E);
                           Out_Ptr := To_Unbounded_String (TmpD);
                        end;
                     else
                        if ETI.Kind = TK_Record then
                           Emit_Discriminant_Check (Ctx, To_String (Src_E.Reg), Comp_T, Is_Access => False);
                        elsif ETI.Kind = TK_Constrained_Array then
                           Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Comp_T, ETI, Src_E);
                        end if;
                        Out_Ptr := Src_E.Reg;
                     end if;
                  end;
               end if;
            end;
         else
            declare
               F, Hi : Unbounded_String;
            begin
               Get_Array_Dim_Bounds (Ctx, Op_Val, 1, F, Hi);
               Out_Ptr := Op_Val.Reg;
               Out_Len := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F), To_String (Hi)));
            end;
         end if;
      end Stage_Concat_Operand;
   begin
      if L_Is_Elem then
         L := Emit_Expr (Ctx, A1_N, Comp_T);
      else
         L := Emit_Expr (Ctx, A1_N, BT);
      end if;
      if R_Is_Elem then
         R_V := Emit_Expr (Ctx, A2_N, Comp_T);
      else
         R_V := Emit_Expr (Ctx, A2_N, BT);
      end if;
      Stage_Concat_Operand (L, L_Is_Elem, L_Ptr, L_Len);
      Stage_Concat_Operand (R_V, R_Is_Elem, R_Ptr, R_Len);

      declare
         Tot64          : constant String := Next_Reg (Ctx.E, "ctot64");
         Tot_Ovf        : constant String := Next_Reg (Ctx.E, "ctov");
         Bytes          : constant String := Next_Reg (Ctx.E, "cbytes");
         Byt_Ovf        : constant String := Next_Reg (Ctx.E, "cbov");
         Buf_U          : Unbounded_String;
         LBy            : constant String := Next_Reg (Ctx.E, "clby");
         RBy            : constant String := Next_Reg (Ctx.E, "crby");
         Dst2           : constant String := Next_Reg (Ctx.E, "cdst2");
         Idx_Lo, Idx_Hi : Unbounded_String;
         Res_F          : Unbounded_String;
         Last64         : constant String := Next_Reg (Ctx.E, "cl64");
         Last_Ovf       : constant String := Next_Reg (Ctx.E, "clov");
         Has_L_Non_Null : Boolean := False;
         L_NN_Reg       : Unbounded_String;
         Saved_RL_R     : Unbounded_String;
      begin
         -- Compute & validate result bounds BEFORE allocating / copying (LRM 4.5.3(5))
         if Ctx.Enable_Checks then
            Emit_Inst (Ctx.E, Tot64 & ", " & Tot_Ovf & " = add_ovf_s.i64 " & To_String (L_Len) & ", " & To_String (R_Len));
            Emit_Check_Fail_If (Ctx, Tot_Ovf);
         else
            Emit_Inst (Ctx.E, Tot64 & " = add.i64 " & To_String (L_Len) & ", " & To_String (R_Len));
         end if;
         Emit_Index_Bounds (Ctx, BTI.Dims (1).Idx_Type, Idx_Lo, Idx_Hi);
         if L_Is_Elem then
            Res_F := Idx_Lo;
         else
            declare
               LF_R, LL_R : Unbounded_String;
               L_Non_Null : constant String := Next_Reg (Ctx.E, "clnn");
               Alt_F      : Unbounded_String;
               Pick_F     : constant String := Next_Reg (Ctx.E, "cpf");
            begin
               Get_Array_Dim_Bounds (Ctx, L, 1, LF_R, LL_R);
               if not R_Is_Elem then
                  declare
                     RF_R, RL_R : Unbounded_String;
                  begin
                     Get_Array_Dim_Bounds (Ctx, R_V, 1, RF_R, RL_R);
                     Alt_F := RF_R;
                     Saved_RL_R := RL_R;
                  end;
               else
                  Alt_F := Idx_Lo;
               end if;
               Emit_Inst (Ctx.E, L_Non_Null & " = cmp_gt_s.i64 " & To_String (L_Len) & ", 0");
               Emit_Inst (Ctx.E, Pick_F & " = select.i64 " & L_Non_Null & ", " & To_String (LF_R) & ", " & To_String (Alt_F));
               Res_F := To_Unbounded_String (Pick_F);
               Has_L_Non_Null := True;
               L_NN_Reg := To_Unbounded_String (L_Non_Null);
            end;
         end if;
         declare
            Tm1 : constant String := Next_Reg (Ctx.E, "ctm1");
         begin
            Emit_Inst (Ctx.E, Tm1 & " = sub.i64 " & Tot64 & ", 1");
            if Ctx.Enable_Checks then
               Emit_Inst (Ctx.E, Last64 & ", " & Last_Ovf & " = add_ovf_s.i64 " & To_String (Res_F) & ", " & Tm1);
               declare
                  NZ  : constant String := Next_Reg (Ctx.E, "cnz");
                  GT  : constant String := Next_Reg (Ctx.E, "cgt");
                  HiB : constant String := Next_Reg (Ctx.E, "chib");
                  Bad : constant String := Next_Reg (Ctx.E, "cbad");
               begin
                  Emit_Inst (Ctx.E, NZ  & " = cmp_gt_s.i64 " & Tot64 & ", 0");
                  Emit_Inst (Ctx.E, GT  & " = cmp_gt_s.i64 " & Last64 & ", " & To_String (Idx_Hi));
                  Emit_Inst (Ctx.E, HiB & " = or.i8 " & Last_Ovf & ", " & GT);
                  Emit_Inst (Ctx.E, Bad & " = and.i8 " & NZ & ", " & HiB);
                  Emit_Check_Fail_If (Ctx, Bad);
               end;
            else
               Emit_Inst (Ctx.E, Last64 & " = add.i64 " & To_String (Res_F) & ", " & Tm1);
            end if;
         end;
         if BTI.Is_Bit_Packed then
            declare
               PByt : constant String := Emit_Packed_Byte_Size (Ctx, Tot64);
               AlB  : constant String := Emit_Clamp_Alloc_Size_I64 (Ctx, PByt, 1, "cbp");
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AlB & ", 1", "ptr", Buf_U);
               Emit_Inst (Ctx.E, "memset " & To_String (Buf_U) & ", 0, " & AlB & ", align 1");
               if L_Is_Elem then
                  declare
                     LB : constant String := Next_Reg (Ctx.E, "clb");
                  begin
                     Emit_Inst (Ctx.E, LB & " = load.i8 " & To_String (L_Ptr) & ", align 1");
                     Emit_Bit_Store (Ctx, To_String (Buf_U), "0", LB);
                  end;
               else
                  Emit_Packed_Bit_Copy (Ctx, To_String (Buf_U), "0", To_String (L_Ptr), To_String (L.Bit_Idx_Reg), To_String (L_Len), May_Alias => False);
               end if;
               if R_Is_Elem then
                  declare
                     RB : constant String := Next_Reg (Ctx.E, "crb");
                  begin
                     Emit_Inst (Ctx.E, RB & " = load.i8 " & To_String (R_Ptr) & ", align 1");
                     Emit_Bit_Store (Ctx, To_String (Buf_U), To_String (L_Len), RB);
                  end;
               else
                  Emit_Packed_Bit_Copy (Ctx, To_String (Buf_U), To_String (L_Len), To_String (R_Ptr), To_String (R_V.Bit_Idx_Reg), To_String (R_Len), May_Alias => False);
               end if;
            end;
         else
            declare
               Bytes_Eff : Unbounded_String;
            begin
               if ESz = 1 then
                  Bytes_Eff := To_Unbounded_String (Tot64);
               elsif Ctx.Enable_Checks then
                  Emit_Inst (Ctx.E, Bytes & ", " & Byt_Ovf & " = mul_ovf_s.i64 " & Tot64 & ", " & Img (ESz));
                  Emit_Check_Fail_If (Ctx, Byt_Ovf, Storage_Error_Tag (Ctx));
                  Bytes_Eff := To_Unbounded_String (Bytes);
               else
                  Emit_Inst (Ctx.E, Bytes & " = mul.i64 " & Tot64 & ", " & Img (ESz));
                  Bytes_Eff := To_Unbounded_String (Bytes);
               end if;
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Bytes_Eff) & ", " & Img (EAl), "ptr", Buf_U);
            end;
            declare
               LBy_S : constant String := Sel_Str (ESz = 1, To_String (L_Len), LBy);
               RBy_S : constant String := Sel_Str (ESz = 1, To_String (R_Len), RBy);
            begin
               if ESz > 1 then
                  Emit_Inst (Ctx.E, LBy & " = mul.i64 " & To_String (L_Len) & ", " & Img (ESz));
               end if;
               Emit_Inst (Ctx.E, "memcpy " & To_String (Buf_U) & ", " & To_String (L_Ptr) & ", " & LBy_S & ", align " &
                 Img (Effective_Align (EAl, Natural (Sel_Int (L_Is_Elem, Integer (EAl), Integer (L.Align))))));
               Emit_Inst (Ctx.E, Dst2 & " = ptr_add.i64 " & To_String (Buf_U) & ", " & LBy_S & " [inbounds]");
               if ESz > 1 then
                  Emit_Inst (Ctx.E, RBy & " = mul.i64 " & To_String (R_Len) & ", " & Img (ESz));
               end if;
               Emit_Inst (Ctx.E, "memcpy " & Dst2 & ", " & To_String (R_Ptr) & ", " & RBy_S & ", align " &
                 Img (Effective_Align (EAl, Natural (Sel_Int (R_Is_Elem, Integer (EAl), Integer (R_V.Align))))));
            end;
            -- P6-W5.8: Deep-copy any embedded dynamic array descriptors so result never aliases operands!
            if Is_DE or else Cg_Expr_Composite.Type_Has_Dyn_Arr (Ctx, Comp_T) then
               declare
                  procedure Deep_Copy_Iter (C : Context; CI_R : String) is
                     CO_R : constant String := Next_Reg (C.E, "ccdo");
                     CP_R : constant String := Next_Reg (C.E, "ccdp");
                  begin
                     Emit_Inst (C.E, CO_R & " = mul.i64 " & CI_R & ", " & Img (ESz));
                     Emit_Inst (C.E, CP_R & " = ptr_add.i64 " & To_String (Buf_U) & ", " & CO_R & " [inbounds]");
                     Cg_Expr_Composite.Emit_Deep_Copy_Elem_At (C, CP_R, Comp_T, Max_Align => EAl);
                  end Deep_Copy_Iter;
                  procedure Run_Deep_Copy is new Emit_Counted_I64_Loop (On_Iter => Deep_Copy_Iter);
               begin
                  Run_Deep_Copy (Ctx, Tot64, "ccd");
               end;
            end if;
         end if;
         declare
            Final_L64 : Unbounded_String := To_Unbounded_String (Last64);
         begin
            if Has_L_Non_Null and then not R_Is_Elem and then Length (Saved_RL_R) > 0 then
               declare
                  PL : constant String := Next_Reg (Ctx.E, "cpl");
               begin
                  Emit_Inst (Ctx.E, PL & " = select.i64 " & To_String (L_NN_Reg) & ", " & Last64 & ", " & To_String (Saved_RL_R));
                  Final_L64 := To_Unbounded_String (PL);
               end;
            end if;
            Res.Kind           := EK_Slice;
            Res.Reg            := Buf_U;
            Res.Pir_Type       := To_Unbounded_String ("ptr");
            Res.Ada_Type       := BT;
            if BTI.Is_Bit_Packed then
               Res.Align := 1;
            else
               Res.Align := EAl;
            end if;
            Res.NDims          := 1;
            Res.First_Regs (1) := Res_F;
            Res.Last_Regs (1)  := Final_L64;
            Res.Is_Bit_Packed  := BTI.Is_Bit_Packed;
            Res.Is_Fresh_Tmp   := True;
         end;
         return Res;
      end;
   end Emit_Concat_Op;

   -- Structural equality / inequality on records or arrays (Op_Pos 7:=, 8:/=)
   function Emit_Composite_Eq
     (Ctx      : Context;
      Op_Pos   : Integer;
      L        : Expr_Val;
      R_V      : Expr_Val;
      LT       : TREE;
      Res_Type : TREE) return Expr_Val
   is
      RTI    : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
      LTI    : constant Type_Info := Get_Type_Info (Ctx, LT);
      Eq_Res : Unbounded_String;
      Res    : Expr_Val;

      function Emit_Val_Equal
        (P1_Reg, P2_Reg : String;
         Val_T          : TREE;
         Is_Dyn_Desc    : Boolean := False;
         Depth          : Natural := 0;
         Align_Override : Natural := 0) return String;

      function Emit_Flat_Mem_Equal
        (P1_Reg     : String;
         P2_Reg     : String;
         Len_I64    : String;
         Al1        : Natural;
         Al2        : Natural;
         Has_Static : Boolean := False;
         Stat_Bytes : Integer_64 := 0) return String
      is
         W : constant Natural := Target_Chunk_Bytes (Ctx);
      begin
         if Has_Static and then Stat_Bytes <= 0 then
            declare
               Z : constant String := Next_Reg (Ctx.E, "feq1");
            begin
               Emit_Inst (Ctx.E, Z & " = const.i8 1");
               return Z;
            end;
         end if;
         if Has_Static
           and then (Stat_Bytes = 1
                     or else (Stat_Bytes = 2 and then W >= 2)
                     or else (Stat_Bytes = 4 and then W >= 4)
                     or else (Stat_Bytes = 8 and then W >= 8))
         then
            declare
               B  : constant Natural := Natural (Stat_Bytes);
               WT : constant String := Word_Pir_Ty (B);
               A1 : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, B), Max_Nat (1, Al1));
               A2 : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, B), Max_Nat (1, Al2));
               V1 : constant String := Next_Reg (Ctx.E, "fmv1");
               V2 : constant String := Next_Reg (Ctx.E, "fmv2");
               Eq : constant String := Next_Reg (Ctx.E, "fmeq");
            begin
               Emit_Inst (Ctx.E, V1 & " = load." & WT & " " & P1_Reg & ", align " & Img (A1));
               Emit_Inst (Ctx.E, V2 & " = load." & WT & " " & P2_Reg & ", align " & Img (A2));
               Emit_Inst (Ctx.E, Eq & " = cmp_eq." & WT & " " & V1 & ", " & V2);
               return Eq;
            end;
         end if;
         declare
            WT     : constant String := Word_Pir_Ty (W);
            A1W    : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, W), Max_Nat (1, Al1));
            A2W    : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, W), Max_Nat (1, Al2));
            Tot_P  : Unbounded_String;
            Lim_P  : Unbounded_String;
            Need_W : Boolean := W > 1;
            Need_T : Boolean := True;
            L_End  : constant String := Next_Label (Ctx.E, "fme_e");
            OutR   : constant String := Next_Reg (Ctx.E, "fmer");
         begin
            if Has_Static then
               declare
                  WL : constant Integer_64 := (Stat_Bytes / Integer_64 (W)) * Integer_64 (W);
               begin
                  Tot_P := To_Unbounded_String (Img (Long_Integer (Stat_Bytes)));
                  if W > 1 then
                     Lim_P  := To_Unbounded_String (Img (Long_Integer (WL)));
                     Need_W := WL > 0;
                     Need_T := (Stat_Bytes mod Integer_64 (W)) /= 0;
                  else
                     Lim_P  := To_Unbounded_String ("0");
                     Need_W := False;
                     Need_T := Stat_Bytes > 0;
                  end if;
               end;
            else
               declare
                  TP : constant String := Next_Reg (Ctx.E, "fmtp");
               begin
                  Emit_Inst (Ctx.E, TP & " = icvt_u.iptr " & Len_I64);
                  Tot_P := To_Unbounded_String (TP);
                  if W > 1 then
                     declare
                        LP : constant String := Next_Reg (Ctx.E, "fmlp");
                     begin
                        Emit_Inst (Ctx.E, LP & " = and.iptr " & TP & ", " & Img (-Integer (W)));
                        Lim_P := To_Unbounded_String (LP);
                     end;
                  else
                     Lim_P  := To_Unbounded_String ("0");
                     Need_W := False;
                  end if;
               end;
            end if;

            if Need_W then
               declare
                  LH    : constant String := Next_Label (Ctx.E, "fmw_h");
                  LB    : constant String := Next_Label (Ctx.E, "fmw_b");
                  L_Aft : constant String := Next_Label (Ctx.E, "fmw_a");
                  Off   : constant String := Next_Reg (Ctx.E, "fmwo");
                  Cnd   : constant String := Next_Reg (Ctx.E, "fmwc");
                  Q1    : constant String := Next_Reg (Ctx.E, "fmwq1");
                  Q2    : constant String := Next_Reg (Ctx.E, "fmwq2");
                  V1    : constant String := Next_Reg (Ctx.E, "fmwv1");
                  V2    : constant String := Next_Reg (Ctx.E, "fmwv2");
                  Neq   : constant String := Next_Reg (Ctx.E, "fmwn");
                  Nx    : constant String := Next_Reg (Ctx.E, "fmwx");
               begin
                  Emit_Term (Ctx.E, "jmp " & LH & "(0)");
                  Emit_Label (Ctx.E, LH, Off & ": iptr");
                  Emit_Inst (Ctx.E, Cnd & " = cmp_lt_u.iptr " & Off & ", " & To_String (Lim_P));
                  if Need_T then
                     Emit_Term (Ctx.E, "br " & Cnd & ", " & LB & ", " & L_Aft);
                  else
                     Emit_Term (Ctx.E, "br " & Cnd & ", " & LB & ", " & L_End & "(1)");
                  end if;
                  Emit_Label (Ctx.E, LB);
                  Emit_Inst (Ctx.E, Q1  & " = ptr_add.iptr " & P1_Reg & ", " & Off & " [inbounds]");
                  Emit_Inst (Ctx.E, Q2  & " = ptr_add.iptr " & P2_Reg & ", " & Off & " [inbounds]");
                  Emit_Inst (Ctx.E, V1  & " = load." & WT & " " & Q1 & ", align " & Img (A1W));
                  Emit_Inst (Ctx.E, V2  & " = load." & WT & " " & Q2 & ", align " & Img (A2W));
                  Emit_Inst (Ctx.E, Neq & " = cmp_ne." & WT & " " & V1 & ", " & V2);
                  Emit_Inst (Ctx.E, Nx  & " = add.iptr " & Off & ", " & Img (W));
                  Emit_Term (Ctx.E, "br " & Neq & ", " & L_End & "(0), " & LH & "(" & Nx & ")");
                  if Need_T then
                     Emit_Label (Ctx.E, L_Aft);
                  end if;
               end;
            end if;

            if Need_T then
               declare
                  LH  : constant String := Next_Label (Ctx.E, "fmb_h");
                  LB  : constant String := Next_Label (Ctx.E, "fmb_b");
                  Off : constant String := Next_Reg (Ctx.E, "fmbo");
                  Cnd : constant String := Next_Reg (Ctx.E, "fmbc");
                  Q1  : constant String := Next_Reg (Ctx.E, "fmbq1");
                  Q2  : constant String := Next_Reg (Ctx.E, "fmbq2");
                  B1  : constant String := Next_Reg (Ctx.E, "fmbv1");
                  B2  : constant String := Next_Reg (Ctx.E, "fmbv2");
                  Neq : constant String := Next_Reg (Ctx.E, "fmbn");
                  Nx  : constant String := Next_Reg (Ctx.E, "fmbx");
               begin
                  Emit_Term (Ctx.E, "jmp " & LH & "(" & To_String (Lim_P) & ")");
                  Emit_Label (Ctx.E, LH, Off & ": iptr");
                  Emit_Inst (Ctx.E, Cnd & " = cmp_lt_u.iptr " & Off & ", " & To_String (Tot_P));
                  Emit_Term (Ctx.E, "br " & Cnd & ", " & LB & ", " & L_End & "(1)");
                  Emit_Label (Ctx.E, LB);
                  Emit_Inst (Ctx.E, Q1  & " = ptr_add.iptr " & P1_Reg & ", " & Off & " [inbounds]");
                  Emit_Inst (Ctx.E, Q2  & " = ptr_add.iptr " & P2_Reg & ", " & Off & " [inbounds]");
                  Emit_Inst (Ctx.E, B1  & " = load.i8 " & Q1 & ", align 1");
                  Emit_Inst (Ctx.E, B2  & " = load.i8 " & Q2 & ", align 1");
                  Emit_Inst (Ctx.E, Neq & " = cmp_ne.i8 " & B1 & ", " & B2);
                  Emit_Inst (Ctx.E, Nx  & " = add.iptr " & Off & ", 1");
                  Emit_Term (Ctx.E, "br " & Neq & ", " & L_End & "(0), " & LH & "(" & Nx & ")");
               end;
            end if;
            Emit_Label (Ctx.E, L_End, OutR & ": i8");
            return OutR;
         end;
      end Emit_Flat_Mem_Equal;

      function Emit_Array_Slice_Equal
        (A1, A2    : Expr_Val;
         Elem_Type : TREE;
         ND        : Natural;
         Next_Dep  : Natural) return String
      is
         ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_Type);
         Is_DE  : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
         ESz    : constant Natural := Elem_Storage_Size (Ctx, ETI);
         All_Eq : Unbounded_String;
         Tot64  : Unbounded_String;
         Tot2   : Unbounded_String;
         L_Chk  : constant String := Next_Label (Ctx.E, "aeq_c");
         L_Hdr  : constant String := Next_Label (Ctx.E, "aeq_h");
         L_Bdy  : constant String := Next_Label (Ctx.E, "aeq_b");
         L_End  : constant String := Next_Label (Ctx.E, "aeq_e");
         I_Reg  : constant String := Next_Reg (Ctx.E, "ai");
         Done   : constant String := Next_Reg (Ctx.E, "ad");
         Nx     : constant String := Next_Reg (Ctx.E, "anx");
         OutR   : constant String := Next_Reg (Ctx.E, "ar");
      begin
         for D_I in 1 .. ND loop
            declare
               F1, L1, F2, L2 : Unbounded_String;
               C1, C2         : Unbounded_String;
               Eq             : constant String := Next_Reg (Ctx.E, "deq");
            begin
               Get_Array_Dim_Bounds (Ctx, A1, D_I, F1, L1);
               Get_Array_Dim_Bounds (Ctx, A2, D_I, F2, L2);
               C1 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F1), To_String (L1)));
               C2 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (F2), To_String (L2)));
               Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & To_String (C1) & ", " & To_String (C2));
               if D_I = 1 then
                  All_Eq := To_Unbounded_String (Eq);
                  Tot64  := C1;
                  Tot2   := C2;
               else
                  declare
                     A2_R : constant String := Next_Reg (Ctx.E, "ae2");
                     M2_R : constant String := Next_Reg (Ctx.E, "am2");
                     N2_R : constant String := Next_Reg (Ctx.E, "an2");
                  begin
                     Emit_Inst (Ctx.E, A2_R & " = and.i8 " & To_String (All_Eq) & ", " & Eq);
                     Emit_Inst (Ctx.E, M2_R & " = mul.i64 " & To_String (Tot64) & ", " & To_String (C1));
                     Emit_Inst (Ctx.E, N2_R & " = mul.i64 " & To_String (Tot2) & ", " & To_String (C2));
                     All_Eq := To_Unbounded_String (A2_R);
                     Tot64  := To_Unbounded_String (M2_R);
                     Tot2   := To_Unbounded_String (N2_R);
                  end;
               end if;
            end;
         end loop;
         -- LRM 4.5.2(7) (c45264a/b): two null arrays of the same type are always equal even if dim lengths differ!
         declare
            Z1 : constant String := Next_Reg (Ctx.E, "az1");
            Z2 : constant String := Next_Reg (Ctx.E, "az2");
            BN : constant String := Next_Reg (Ctx.E, "abn");
         begin
            Emit_Inst (Ctx.E, Z1 & " = cmp_eq.i64 " & To_String (Tot64) & ", 0");
            Emit_Inst (Ctx.E, Z2 & " = cmp_eq.i64 " & To_String (Tot2) & ", 0");
            Emit_Inst (Ctx.E, BN & " = and.i8 " & Z1 & ", " & Z2);
            Emit_Term (Ctx.E, "br " & BN & ", " & L_End & "(1), " & L_Chk);
            Emit_Label (Ctx.E, L_Chk);
         end;
         if Get_Type_Info (Ctx, A1.Ada_Type).Is_Bit_Packed or else Get_Type_Info (Ctx, A2.Ada_Type).Is_Bit_Packed then
            Emit_Term (Ctx.E, "br " & To_String (All_Eq) & ", " & L_Hdr & "(0), " & L_End & "(0)");
            Emit_Label (Ctx.E, L_Hdr, I_Reg & ": i64");
            Emit_Inst (Ctx.E, Done & " = cmp_ge_s.i64 " & I_Reg & ", " & To_String (Tot64));
            Emit_Term (Ctx.E, "br " & Done & ", " & L_End & "(1), " & L_Bdy);
            Emit_Label (Ctx.E, L_Bdy);
            declare
               B1  : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (Ctx, A1, I_Reg);
               B2  : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (Ctx, A2, I_Reg);
               Neq : constant String := Next_Reg (Ctx.E, "pbn");
            begin
               Emit_Inst (Ctx.E, Neq & " = cmp_ne.i8 " & B1 & ", " & B2);
               Emit_Inst (Ctx.E, Nx & " = add.i64 " & I_Reg & ", 1 [unsafe_s]");
               Emit_Term (Ctx.E, "br " & Neq & ", " & L_End & "(0), " & L_Hdr & "(" & Nx & ")");
            end;
            Emit_Label (Ctx.E, L_End, OutR & ": i8");
         elsif (ETI.Kind = TK_Record or else ETI.Kind = TK_Constrained_Array)
           or else Is_Float_Type (Subst_Resolve_Type (Ctx, Elem_Type))
         then
            Emit_Term (Ctx.E, "br " & To_String (All_Eq) & ", " & L_Hdr & "(0), " & L_End & "(0)");
            Emit_Label (Ctx.E, L_Hdr, I_Reg & ": i64");
            Emit_Inst (Ctx.E, Done & " = cmp_ge_s.i64 " & I_Reg & ", " & To_String (Tot64));
            Emit_Term (Ctx.E, "br " & Done & ", " & L_End & "(1), " & L_Bdy);
            Emit_Label (Ctx.E, L_Bdy);
            declare
               EP1 : constant String := Emit_Elem_Ptr (Ctx, ETI, To_String (A1.Reg), I_Reg);
               EP2 : constant String := Emit_Elem_Ptr (Ctx, ETI, To_String (A2.Reg), I_Reg);
               EEq : constant String := Emit_Val_Equal (EP1, EP2, Elem_Type, Is_Dyn_Desc => Is_DE, Depth => Next_Dep);
            begin
               Emit_Inst (Ctx.E, Nx & " = add.i64 " & I_Reg & ", 1 [unsafe_s]");
               Emit_Term (Ctx.E, "br " & EEq & ", " & L_Hdr & "(" & Nx & "), " & L_End & "(0)");
            end;
            Emit_Label (Ctx.E, L_End, OutR & ": i8");
         else
            declare
               L_Go      : constant String := Next_Label (Ctx.E, "aeq_g");
               Byt       : constant String := Next_Reg (Ctx.E, "byt");
               TI1       : constant Type_Info := Get_Type_Info (Ctx, A1.Ada_Type);
               TI2       : constant Type_Info := Get_Type_Info (Ctx, A2.Ada_Type);
               Has_St_B  : Boolean := False;
               Stat_B    : Integer_64 := 0;
               St1, St2  : Boolean := False;
               N1, N2    : Integer_64 := 0;
            begin
               if A1.Has_Static_Len1 and then ND = 1 then
                  St1 := True; N1 := A1.Static_Len1;
               elsif A1.Kind /= EK_Slice and then TI1.Kind = TK_Constrained_Array and then not TI1.Is_Dynamic then
                  Cg_Expr_Arrays.Static_Array_Total_Elems (TI1, N1, St1);
               end if;
               if A2.Has_Static_Len1 and then ND = 1 then
                  St2 := True; N2 := A2.Static_Len1;
               elsif A2.Kind /= EK_Slice and then TI2.Kind = TK_Constrained_Array and then not TI2.Is_Dynamic then
                  Cg_Expr_Arrays.Static_Array_Total_Elems (TI2, N2, St2);
               end if;
               if St1 and then St2 and then N1 = N2 and then N1 >= 0 then
                  Has_St_B := True;
                  Stat_B   := N1 * Integer_64 (ESz);
               end if;
               Emit_Term (Ctx.E, "br " & To_String (All_Eq) & ", " & L_Go & ", " & L_End & "(0)");
               Emit_Label (Ctx.E, L_Go);
               if not Has_St_B then
                  Emit_Inst (Ctx.E, Byt & " = mul.i64 " & To_String (Tot64) & ", " & Img (ESz));
               end if;
               declare
                  EqR : constant String :=
                    Emit_Flat_Mem_Equal (To_String (A1.Reg), To_String (A2.Reg), Byt,
                      Max_Nat (1, A1.Align), Max_Nat (1, A2.Align),
                      Has_Static => Has_St_B, Stat_Bytes => Stat_B);
               begin
                  Emit_Term (Ctx.E, "jmp " & L_End & "(" & EqR & ")");
               end;
               Emit_Label (Ctx.E, L_End, OutR & ": i8");
            end;
         end if;
         return OutR;
      end Emit_Array_Slice_Equal;

      function Emit_Val_Equal
        (P1_Reg, P2_Reg : String;
         Val_T          : TREE;
         Is_Dyn_Desc    : Boolean := False;
         Depth          : Natural := 0;
         Align_Override : Natural := 0) return String
      is
         RT  : constant TREE := Subst_Resolve_Type (Ctx, Val_T);
         VTI : constant Type_Info := Get_Type_Info (Ctx, RT);
      begin
         if Depth > 32 or else VTI.Kind = TK_Void then
            declare
               Z : constant String := Next_Reg (Ctx.E, "feq1");
            begin
               Emit_Inst (Ctx.E, Z & " = const.i8 1");
               return Z;
            end;
         end if;

         if Is_Dyn_Desc then
            -- Both P1_Reg and P2_Reg point to @__ada_arr_desc structs
            declare
               UV1, UV2 : Expr_Val;
               ND       : constant Natural := Max_Nat (1, Min_Nat (VTI.NDims, Max_Array_Dims));
               D_Ty     : constant String := Get_Arr_Desc_Type (Ctx, ND);
               DAl      : Natural := Target_Arr_Desc_Align (Ctx);
            begin
               if Align_Override > 0 then
                  DAl := Min_Nat (Target_Arr_Desc_Align (Ctx), Align_Override);
               end if;
               Emit_Unpack_Arr_Desc (Ctx, P1_Reg, RT, UV1, Desc_Ty => D_Ty, Align => DAl);
               Emit_Unpack_Arr_Desc (Ctx, P2_Reg, RT, UV2, Desc_Ty => D_Ty, Align => DAl);
               return Emit_Array_Slice_Equal (UV1, UV2, VTI.Elem_Type, ND, Depth + 1);
            end;
         elsif VTI.Kind = TK_Scalar then
            declare
               V1   : constant String := Next_Reg (Ctx.E, "sv1");
               V2   : constant String := Next_Reg (Ctx.E, "sv2");
               Eq   : constant String := Next_Reg (Ctx.E, "seq");
               PT_S : constant String := To_String (VTI.Pir_Type);
               LdAl : Natural;
            begin
               if Align_Override > 0 then
                  LdAl := Align_Override;
               else
                  LdAl := Max_Nat (1, VTI.Align);
               end if;
               Emit_Inst (Ctx.E, V1 & " = load." & PT_S & " " & P1_Reg & ", align " & Img (LdAl));
               Emit_Inst (Ctx.E, V2 & " = load." & PT_S & " " & P2_Reg & ", align " & Img (LdAl));
               if PT_S = "f32" or else PT_S = "f64" then
                  Emit_Inst (Ctx.E, Eq & " = fcmp_oeq." & PT_S & " " & V1 & ", " & V2);
               else
                  Emit_Inst (Ctx.E, Eq & " = cmp_eq." & PT_S & " " & V1 & ", " & V2);
               end if;
               return Eq;
            end;
         elsif VTI.Kind = TK_Constrained_Array and then not VTI.Is_Dynamic then
            declare
               ETI     : constant Type_Info := Get_Type_Info (Ctx, VTI.Elem_Type);
               N_Tot   : Integer_64;
               N_Valid : Boolean;
            begin
               Cg_Expr_Arrays.Static_Array_Total_Elems (VTI, N_Tot, N_Valid);
               if not N_Valid or else N_Tot <= 0 then
                  declare
                     Z : constant String := Next_Reg (Ctx.E, "aeq1");
                  begin
                     Emit_Inst (Ctx.E, Z & " = const.i8 1");
                     return Z;
                  end;
               end if;
               if VTI.Is_Bit_Packed then
                  declare
                     PW_B : constant Natural := Small_Packed_Word_Bytes (Ctx, VTI);
                  begin
                     if PW_B > 0 and then N_Tot = Integer_64 (PW_B * 8) then
                        declare
                           Al_E : constant Natural :=
                             Natural (Sel_Int (Align_Override > 0, Integer (Align_Override), Integer (Max_Nat (1, VTI.Align))));
                        begin
                           return Emit_Flat_Mem_Equal (P1_Reg, P2_Reg, Img (PW_B), Al_E, Al_E,
                             Has_Static => True, Stat_Bytes => Integer_64 (PW_B));
                        end;
                     end if;
                  end;
               elsif ETI.Kind = TK_Scalar and then not Is_Float_Type (Subst_Resolve_Type (Ctx, VTI.Elem_Type)) then
                  declare
                     ESz_C : constant Natural := Elem_Storage_Size (Ctx, ETI);
                     Al_E  : constant Natural :=
                       Natural (Sel_Int (Align_Override > 0, Integer (Align_Override), Integer (Max_Nat (1, VTI.Align))));
                     Byt_N : constant Integer_64 := N_Tot * Integer_64 (ESz_C);
                  begin
                     return Emit_Flat_Mem_Equal (P1_Reg, P2_Reg, Img (Long_Integer (Byt_N)), Al_E, Al_E,
                       Has_Static => True, Stat_Bytes => Byt_N);
                  end;
               end if;
               declare
                  L_H  : constant String := Next_Label (Ctx.E, "caq_h");
                  L_B  : constant String := Next_Label (Ctx.E, "caq_b");
                  L_E  : constant String := Next_Label (Ctx.E, "caq_e");
                  IR   : constant String := Next_Reg (Ctx.E, "cai");
                  Dn   : constant String := Next_Reg (Ctx.E, "cad");
                  EEq  : Unbounded_String;
                  Nx   : constant String := Next_Reg (Ctx.E, "canx");
                  OutR : constant String := Next_Reg (Ctx.E, "car");
               begin
                  Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
                  Emit_Label (Ctx.E, L_H, IR & ": i64");
                  Emit_Inst (Ctx.E, Dn & " = cmp_ge_s.i64 " & IR & ", " & Img (Long_Integer (N_Tot)));
                  Emit_Term (Ctx.E, "br " & Dn & ", " & L_E & "(1), " & L_B);
                  Emit_Label (Ctx.E, L_B);
                  if VTI.Is_Bit_Packed then
                     declare
                        B1 : constant String := Emit_Bit_Load (Ctx, P1_Reg, IR);
                        B2 : constant String := Emit_Bit_Load (Ctx, P2_Reg, IR);
                        EQ : constant String := Next_Reg (Ctx.E, "pbce");
                     begin
                        Emit_Inst (Ctx.E, EQ & " = cmp_eq.i8 " & B1 & ", " & B2);
                        EEq := To_Unbounded_String (EQ);
                     end;
                  else
                     declare
                        EP1    : constant String := Emit_Elem_Ptr (Ctx, ETI, P1_Reg, IR);
                        EP2    : constant String := Emit_Elem_Ptr (Ctx, ETI, P2_Reg, IR);
                        Sub_Al : Natural := 0;
                     begin
                        if Align_Override > 0 then
                           Sub_Al := Min_Nat (Align_Override, Max_Nat (1, ETI.Align));
                        end if;
                        EEq := To_Unbounded_String (Emit_Val_Equal (EP1, EP2, VTI.Elem_Type,
                          Is_Dyn_Desc    => (ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic),
                          Depth          => Depth + 1,
                          Align_Override => Sub_Al));
                     end;
                  end if;
                  Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
                  Emit_Term (Ctx.E, "br " & To_String (EEq) & ", " & L_H & "(" & Nx & "), " & L_E & "(0)");
                  Emit_Label (Ctx.E, L_E, OutR & ": i8");
                  return OutR;
               end;
            end;
         elsif VTI.Kind = TK_Record then
            declare
               BR     : constant TREE := Subst_Base_Type (Ctx, RT);
               DS     : constant TREE := Rec_Disc_S (BR);
               CL     : constant TREE := Rec_Comp_List (BR);
               ResA   : constant String := Next_Reg (Ctx.E, "reqa");
               L_Fail : constant String := Next_Label (Ctx.E, "req_f");
               L_Done : constant String := Next_Label (Ctx.E, "req_d");
               OutR   : constant String := Next_Reg (Ctx.E, "reqr");

               procedure Check_Field (CID : TREE) is
                  Can_C : constant TREE := Canonical_Def (CID);
                  CK    : constant Unsigned_32 := Tree_Key (Can_C);
               begin
                  if not Field_Maps.Contains (Ctx.Fields, CK) then return; end if;
                  declare
                     FE   : constant Field_Entry := Field_Maps.Element (Ctx.Fields, CK);
                     CT   : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Can_C));
                     CTI  : constant Type_Info := Get_Type_Info (Ctx, CT);
                     FEq  : Unbounded_String;
                     L_Nx : constant String := Next_Label (Ctx.E, "req_n");
                  begin
                     if Uses_Bitfield_Access (Ctx, FE, CT) and then CTI.Kind = TK_Scalar then
                        declare
                           V1   : constant String := Cg_Expr_Composite.Emit_Bitfield_Load (Ctx, P1_Reg, FE, CT);
                           V2   : constant String := Cg_Expr_Composite.Emit_Bitfield_Load (Ctx, P2_Reg, FE, CT);
                           Eq   : constant String := Next_Reg (Ctx.E, "bfeq");
                           PT_F : constant String := To_String (CTI.Pir_Type);
                        begin
                           if PT_F = "f32" or else PT_F = "f64" then
                              Emit_Inst (Ctx.E, Eq & " = fcmp_oeq." & PT_F & " " & V1 & ", " & V2);
                           else
                              Emit_Inst (Ctx.E, Eq & " = cmp_eq." & PT_F & " " & V1 & ", " & V2);
                           end if;
                           FEq := To_Unbounded_String (Eq);
                        end;
                     else
                        declare
                           FP1 : constant String := Cg_Expr_Composite.Emit_Field_Addr (Ctx, P1_Reg, To_String (VTI.Pir_Type), FE, "rf1");
                           FP2 : constant String := Cg_Expr_Composite.Emit_Field_Addr (Ctx, P2_Reg, To_String (VTI.Pir_Type), FE, "rf2");
                           FA  : constant Natural := Explicit_Field_Align (FE, CTI.Align);
                           Al  : Natural := FA;
                        begin
                           if Align_Override > 0 then
                              Al := Min_Nat (Align_Override, FA);
                           end if;
                           FEq := To_Unbounded_String (Emit_Val_Equal (FP1, FP2, CT,
                             Is_Dyn_Desc    => (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic),
                             Depth          => Depth + 1,
                             Align_Override => Al));
                        end;
                     end if;
                     Emit_Term (Ctx.E, "br " & To_String (FEq) & ", " & L_Nx & ", " & L_Fail);
                     Emit_Label (Ctx.E, L_Nx);
                  end;
               end Check_Field;

               procedure On_Comp (Comp_Id : TREE; Var_Decl : TREE) is
                  pragma Unreferenced (Var_Decl);
               begin
                  Check_Field (Comp_Id);
               end On_Comp;
               procedure Walk_Comp_Decls is new Diana_Util.For_Each_Comp_Decl (On_Comp_Id => On_Comp);

               procedure Check_Comp_List (CList : TREE) is
                  VP : TREE;
               begin
                  if Is_Void_Tree (CList) or else KIND (CList) /= DN_COMP_LIST then return; end if;
                  Walk_Comp_Decls (CList);
                  VP := D (AS_VARIANT_PART, CList);
                  if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART then
                     declare
                        D_Name : constant TREE := D (AS_NAME, VP);
                        D_Def  : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D_Name)));
                        DK     : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, BR, D_Def);
                     begin
                        if Field_Maps.Contains (Ctx.Fields, DK) and then not Is_Void_Tree (D (AS_VARIANT_S, VP)) then
                           declare
                              DFE  : constant Field_Entry := Field_Maps.Element (Ctx.Fields, DK);
                              DT_A : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
                              DTI  : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                              DAl  : constant Natural := Natural (Sel_Int (Align_Override > 0, Integer (Align_Override), 8));
                              DV64 : constant String := Cg_Expr_Composite.Emit_Load_Field_I64 (Ctx, P1_Reg, To_String (VTI.Pir_Type), DFE, DT_A, DTI, Max_Align => DAl);
                              procedure Handle_Var (C : Context; VCL : TREE) is
                              begin
                                 Check_Comp_List (VCL);
                              end Handle_Var;
                              procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                           begin
                              Dispatch_V (Ctx, VP, DV64, DT_A, "vp");
                           end;
                        end if;
                     end;
                  end if;
               end Check_Comp_List;
            begin
               Emit_Entry_Alloca (Ctx.E, ResA & " = alloca i8, align 1");
               Emit_Inst (Ctx.E, "store.i8 1, " & ResA & ", align 1");
               if not Is_Void_Tree (DS) then
                  declare
                     DL : SEQ_TYPE := LIST (DS);
                     DD : TREE;
                  begin
                     while not IS_EMPTY (DL) loop
                        POP (DL, DD);
                        declare
                           NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                           DID : TREE;
                        begin
                           while not IS_EMPTY (NS) loop
                              POP (NS, DID);
                              Check_Field (DID);
                           end loop;
                        end;
                     end loop;
                  end;
               end if;
               Check_Comp_List (CL);
               Emit_Term (Ctx.E, "jmp " & L_Done);
               Emit_Label (Ctx.E, L_Fail);
               Emit_Inst (Ctx.E, "store.i8 0, " & ResA & ", align 1");
               Emit_Term (Ctx.E, "jmp " & L_Done);
               Emit_Label (Ctx.E, L_Done);
               Emit_Inst (Ctx.E, OutR & " = load.i8 " & ResA & ", align 1");
               return OutR;
            end;
         else
            declare
               Z : constant String := Next_Reg (Ctx.E, "feq1");
            begin
               Emit_Inst (Ctx.E, Z & " = const.i8 1");
               return Z;
            end;
         end if;
      end Emit_Val_Equal;
   begin
      if LTI.Kind = TK_Record then
         -- Null record (0 discriminants & 0 components): always equal (LRM 4.5.2, c37411a)!
         declare
            BR          : constant TREE := Subst_Base_Type (Ctx, LT);
            DS          : constant TREE := Rec_Disc_S (BR);
            CL          : constant TREE := Rec_Comp_List (BR);
            Has_D       : constant Boolean := not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS));
            Has_C       : constant Boolean := not Is_Void_Tree (CL) and then
              ((not Is_Void_Tree (D (AS_DECL_S, CL)) and then not IS_EMPTY (LIST (D (AS_DECL_S, CL))))
               or else not Is_Void_Tree (D (AS_VARIANT_PART, CL)));
            Is_Null_Rec : constant Boolean := not Has_D and then not Has_C;
         begin
            if Is_Null_Rec then
               declare
                  OutR : constant String := Next_Reg (Ctx.E, "neq");
               begin
                  Emit_Inst (Ctx.E, OutR & " = const.i8 1");
                  Eq_Res := To_Unbounded_String (OutR);
               end;
            else
               Eq_Res := To_Unbounded_String (Emit_Val_Equal (To_String (L.Reg), To_String (R_V.Reg), LT));
            end if;
         end;
      else
         -- All 1D..4D arrays (constrained or unconstrained): check all dim lengths match first (c45264c), then compare!
         declare
            ND : constant Natural := Max_Nat (1, Min_Nat (LTI.NDims, Max_Array_Dims));
         begin
            Eq_Res := To_Unbounded_String (Emit_Array_Slice_Equal (L, R_V, LTI.Elem_Type, ND, Next_Dep => 1));
         end;
      end if;

      Res.Kind     := EK_Scalar;
      Res.Ada_Type := Res_Type;
      Res.Pir_Type := To_Unbounded_String ("i8");
      Res.Align    := RTI.Align;
      if Op_Pos = 8 then
         declare
            Inv : constant String := Next_Reg (Ctx.E, "neq");
         begin
            Emit_Inst (Ctx.E, Inv & " = xor.i8 " & To_String (Eq_Res) & ", 1");
            Res.Reg := To_Unbounded_String (Inv);
         end;
      else
         Res.Reg := Eq_Res;
      end if;
      return Res;
   end Emit_Composite_Eq;

   -- 1D discrete array lexicographical ordering (<, <=, >, >=)
   function Emit_Array_Rel_Op
     (Ctx      : Context;
      Op_Pos   : Integer;
      L        : Expr_Val;
      R_V      : Expr_Val;
      LT       : TREE;
      Res_Type : TREE) return Expr_Val
   is
      BT     : constant TREE := Subst_Base_Type (Ctx, LT);
      ET     : constant TREE := Subst_Tree (Ctx, D (SM_COMP_TYPE, BT));
      ETI    : constant Type_Info := Get_Type_Info (Ctx, ET);
      EP     : constant String := To_String (ETI.Pir_Type);
      F1, L1, F2, L2 : Unbounded_String;
      Mlt    : constant String := Next_Reg (Ctx.E, "rmlt");
      Min64  : constant String := Next_Reg (Ctx.E, "rm64");
      L_H    : constant String := Next_Label (Ctx.E, "ar_lh");
      L_B    : constant String := Next_Label (Ctx.E, "ar_lb");
      L_D    : constant String := Next_Label (Ctx.E, "ar_ld");
      L_E    : constant String := Next_Label (Ctx.E, "ar_le");
      IR     : constant String := Next_Reg (Ctx.E, "ari");
      Done   : constant String := Next_Reg (Ctx.E, "ard");
      Neq    : constant String := Next_Reg (Ctx.E, "ane");
      ECmp   : constant String := Next_Reg (Ctx.E, "aec");
      LCmp   : constant String := Next_Reg (Ctx.E, "alc");
      Nx     : constant String := Next_Reg (Ctx.E, "anx");
      OutR   : constant String := Next_Reg (Ctx.E, "aor");
      CmpOp  : constant String := Rel_Cmp_Op (Op_Pos, Is_Real => False, Is_Uns => False);
      E_Uns  : constant Boolean := Is_Unsigned_Scalar (ET, EP);
      ECmpOp : constant String := Rel_Cmp_Op (Op_Pos, Is_Real => False, Is_Uns => E_Uns);
      Res    : Expr_Val;
   begin
      Get_Array_Dim_Bounds (Ctx, L, 1, F1, L1);
      Get_Array_Dim_Bounds (Ctx, R_V, 1, F2, L2);
      declare
         Len1 : constant String := Emit_Dim_Len_I64 (Ctx, To_String (F1), To_String (L1));
         Len2 : constant String := Emit_Dim_Len_I64 (Ctx, To_String (F2), To_String (L2));
      begin
         Emit_Inst (Ctx.E, Mlt & " = cmp_lt_s.i64 " & Len1 & ", " & Len2);
         Emit_Inst (Ctx.E, Min64 & " = select.i64 " & Mlt & ", " & Len1 & ", " & Len2);
         Emit_Inst (Ctx.E, LCmp & " = " & CmpOp & ".i64 " & Len1 & ", " & Len2);
      end;
      Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
      Emit_Label (Ctx.E, L_H, IR & ": i64");
      Emit_Inst (Ctx.E, Done & " = cmp_ge_s.i64 " & IR & ", " & Min64);
      Emit_Term (Ctx.E, "br " & Done & ", " & L_E & "(" & LCmp & "), " & L_B);
      Emit_Label (Ctx.E, L_B);
      if Get_Type_Info (Ctx, LT).Is_Bit_Packed then
         declare
            D1 : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (Ctx, L, IR);
            D2 : constant String := Cg_Expr_Arrays.Emit_Bit_Load_At (Ctx, R_V, IR);
         begin
            Emit_Inst (Ctx.E, Neq & " = cmp_ne.i8 " & D1 & ", " & D2);
            Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
            Emit_Term (Ctx.E, "br " & Neq & ", " & L_D & ", " & L_H & "(" & Nx & ")");
            Emit_Label (Ctx.E, L_D);
            Emit_Inst (Ctx.E, ECmp & " = " & ECmpOp & ".i8 " & D1 & ", " & D2);
         end;
      else
         declare
            Q1 : constant String := Next_Reg (Ctx.E, "aq1");
            Q2 : constant String := Next_Reg (Ctx.E, "aq2");
            V1 : constant String := Next_Reg (Ctx.E, "av1");
            V2 : constant String := Next_Reg (Ctx.E, "av2");
         begin
            Emit_Inst (Ctx.E, Q1 & " = elem_ptr " & EP & ", " & To_String (L.Reg) & ", " & IR);
            Emit_Inst (Ctx.E, Q2 & " = elem_ptr " & EP & ", " & To_String (R_V.Reg) & ", " & IR);
            Emit_Inst (Ctx.E, V1 & " = load." & EP & " " & Q1 & ", align " & Img (Effective_Align (ETI.Align, L.Align)));
            Emit_Inst (Ctx.E, V2 & " = load." & EP & " " & Q2 & ", align " & Img (Effective_Align (ETI.Align, R_V.Align)));
            declare
               D1 : constant String := Emit_Mem_Decode_Scalar (Ctx, V1, EP, ET);
               D2 : constant String := Emit_Mem_Decode_Scalar (Ctx, V2, EP, ET);
            begin
               Emit_Inst (Ctx.E, Neq & " = cmp_ne." & EP & " " & D1 & ", " & D2);
               Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
               Emit_Term (Ctx.E, "br " & Neq & ", " & L_D & ", " & L_H & "(" & Nx & ")");
               Emit_Label (Ctx.E, L_D);
               Emit_Inst (Ctx.E, ECmp & " = " & ECmpOp & "." & EP & " " & D1 & ", " & D2);
            end;
         end;
      end if;
      Emit_Term (Ctx.E, "jmp " & L_E & "(" & ECmp & ")");
      Emit_Label (Ctx.E, L_E, OutR & ": i8");
      Res.Kind     := EK_Scalar;
      Res.Reg      := To_Unbounded_String (OutR);
      Res.Pir_Type := To_Unbounded_String ("i8");
      Res.Ada_Type := Res_Type;
      Res.Align    := 1;
      return Res;
   end Emit_Array_Rel_Op;

   -- Scalar binary operators (fixed-point, integer, float, boolean, enumeration, access)
   function Emit_Scalar_Binary_Op
     (Ctx      : Context;
      Op_Pos   : Integer;
      A1_N     : TREE;
      A2_N     : TREE;
      L        : Expr_Val;
      R_V      : Expr_Val;
      LT       : TREE;
      Res_Type : TREE) return Expr_Val
   is
      RTI : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
      PT  : constant String := To_String (L.Pir_Type);
      Res : Expr_Val;
   begin
      Res.Kind     := EK_Scalar;
      Res.Ada_Type := Res_Type;
      Res.Pir_Type := RTI.Pir_Type;
      Res.Align    := RTI.Align;

      -- Fixed-point * Fixed-point and Fixed-point / Fixed-point -> universal_fixed (f64)
      if (Op_Pos = 15 or else Op_Pos = 16)
        and then Is_Fixed_Type (LT) and then Is_Fixed_Type (Subst_Resolve_Type (Ctx, R_V.Ada_Type))
      then
         declare
            RT_Op : constant TREE := Subst_Resolve_Type (Ctx, R_V.Ada_Type);
            LS    : constant String := Cg_Expr_Scalar.Emit_Fixed_Ticks_To_F64 (Ctx, To_String (L.Reg), LT, "fl");
            RS    : constant String := Cg_Expr_Scalar.Emit_Fixed_Ticks_To_F64 (Ctx, To_String (R_V.Reg), RT_Op, "fr");
            OReg  : constant String := Next_Reg (Ctx.E, "uf");
         begin
            if Op_Pos = 15 then
               Emit_Inst (Ctx.E, OReg & " = fmul.f64 " & LS & ", " & RS);
            else
               if Ctx.Enable_Checks then
                  declare
                     RZ : constant String := Next_Reg (Ctx.E, "fxdz");
                  begin
                     Emit_Inst (Ctx.E, RZ & " = cmp_eq." & To_String (R_V.Pir_Type) & " " & To_String (R_V.Reg) & ", 0");
                     Emit_Check_Fail_If (Ctx, RZ);
                  end;
               end if;
               Emit_Inst (Ctx.E, OReg & " = fdiv.f64 " & LS & ", " & RS);
            end if;
            Res.Reg      := To_Unbounded_String (OReg);
            Res.Pir_Type := To_Unbounded_String ("f64");
            Res.Align    := Target_Scalar_Align (Ctx, 8);
            return Res;
         end;
      end if;

      -- Coerce operands cleanly (including fixed-point vs universal_real, Integer * Fixed, and float vs int)
      declare
         L_Reg   : Unbounded_String := L.Reg;
         R_Reg   : Unbounded_String := R_V.Reg;
         Op_PT   : Unbounded_String := To_Unbounded_String (PT);
         Is_Real : Boolean := (PT = "f32" or else PT = "f64");
         Out_R   : constant String := Next_Reg (Ctx.E, "b");
      begin
         if Op_Pos = 15 and then Is_Fixed_Type (R_V.Ada_Type) and then not Is_Fixed_Type (LT) then
            declare
               R_PT : constant String := To_String (R_V.Pir_Type);
               Max_B : constant Natural := Max_Nat (32, Max_Nat (Int_Bits_Of_Pir (PT), Int_Bits_Of_Pir (R_PT)));
               Use_W : constant String := Sel_Str (Max_B >= 64, "i64", "i32");
            begin
               Op_PT   := To_Unbounded_String (Use_W);
               Is_Real := False;
               if PT /= Use_W then
                  L_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L_Reg), PT, Use_W,
                             Is_Unsigned => Is_Unsigned_Scalar (LT, PT)));
               end if;
               if R_PT /= Use_W then
                  R_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R_Reg), R_PT, Use_W));
               end if;
            end;
         elsif Is_Fixed_Type (LT) and then (To_String (R_V.Pir_Type) = "f32" or else To_String (R_V.Pir_Type) = "f64") then
            R_Reg := To_Unbounded_String (Cg_Expr_Scalar.Emit_F64_To_Fixed_Ticks (Ctx, To_String (R_Reg), To_String (R_V.Pir_Type), LT, PT));
         elsif Is_Fixed_Type (R_V.Ada_Type) and then Is_Real then
            Op_PT   := R_V.Pir_Type;
            Is_Real := False;
            L_Reg   := To_Unbounded_String (Cg_Expr_Scalar.Emit_F64_To_Fixed_Ticks (Ctx, To_String (L_Reg), PT, R_V.Ada_Type, To_String (Op_PT)));
         elsif Op_Pos /= 20 and then To_String (R_V.Pir_Type) /= PT then
            if not Is_Real and then (To_String (R_V.Pir_Type) = "f32" or else To_String (R_V.Pir_Type) = "f64") then
               Op_PT   := R_V.Pir_Type;
               Is_Real := True;
               L_Reg   := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (L_Reg), PT, To_String (Op_PT),
                            Is_Unsigned => Is_Unsigned_Scalar (LT, PT)));
            elsif not Is_Real and then PT /= "ptr" and then To_String (R_V.Pir_Type) /= "ptr"
              and then Int_Bits_Of_Pir (To_String (R_V.Pir_Type)) > Int_Bits_Of_Pir (PT)
            then
               Op_PT := R_V.Pir_Type;
               L_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L_Reg), PT, To_String (Op_PT),
                          Is_Unsigned => Is_Unsigned_Scalar (LT, PT)));
            else
               R_Reg := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (R_Reg), To_String (R_V.Pir_Type), PT,
                          Is_Unsigned => Is_Unsigned_Scalar (R_V.Ada_Type, To_String (R_V.Pir_Type))));
            end if;
         end if;

         -- P3-1.3 / P5-R1: Widen 'Size-packed integer operands (i8/i16/i32) to T'Base's signed arithmetic width
         -- so Byte(120)+Byte(20), U32(3e9)/2, U16_64(50000)*50000, etc. use T'Base semantics!
         if not Is_Real and then (To_String (Op_PT) = "i8" or else To_String (Op_PT) = "i16" or else To_String (Op_PT) = "i32")
           and then Op_Pos in 7 .. 20
           and then (Is_Integer_Type (LT) or else Is_Integer_Type (R_V.Ada_Type)
                     or else Is_Fixed_Type (LT) or else Is_Fixed_Type (R_V.Ada_Type))
         then
            declare
               Cur_PT : constant String := To_String (Op_PT);
               W_PT_S : constant String := Widen_Int_Arith_Type (Ctx, Cur_PT, LT, R_V.Ada_Type);
            begin
               if W_PT_S /= Cur_PT then
                  L_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L_Reg), Cur_PT, W_PT_S,
                             Is_Unsigned => Is_Unsigned_Scalar (LT, Cur_PT)));
                  if Op_Pos /= 20 then
                     R_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R_Reg), Cur_PT, W_PT_S,
                                Is_Unsigned => Is_Unsigned_Scalar (R_V.Ada_Type, Cur_PT)));
                  end if;
                  Op_PT := To_Unbounded_String (W_PT_S);
               end if;
            end;
         end if;

         declare
            Use_PT : constant String := To_String (Op_PT);
            Use_L  : constant String := To_String (L_Reg);
            Use_R  : constant String := To_String (R_Reg);
         begin
            case Op_Pos is
               when 0 => -- AND
                  Emit_Inst (Ctx.E, Out_R & " = and." & Use_PT & " " & Use_L & ", " & Use_R);
               when 1 => -- OR
                  Emit_Inst (Ctx.E, Out_R & " = or." & Use_PT & " " & Use_L & ", " & Use_R);
               when 2 => -- XOR
                  Emit_Inst (Ctx.E, Out_R & " = xor." & Use_PT & " " & Use_L & ", " & Use_R);
               when 7 => -- =
                  if Is_Real then
                     Emit_Inst (Ctx.E, Out_R & " = fcmp_oeq." & Use_PT & " " & Use_L & ", " & Use_R);
                  else
                     Emit_Inst (Ctx.E, Out_R & " = cmp_eq." & Use_PT & " " & Use_L & ", " & Use_R);
                  end if;
               when 8 => -- /=
                  if Is_Real then
                     Emit_Inst (Ctx.E, Out_R & " = fcmp_une." & Use_PT & " " & Use_L & ", " & Use_R);
                  else
                     Emit_Inst (Ctx.E, Out_R & " = cmp_ne." & Use_PT & " " & Use_L & ", " & Use_R);
                  end if;
               when 9 | 10 | 11 | 12 => -- <, <=, >, >=
                  declare
                     Is_Uns_C : Boolean := False;
                  begin
                     if not Is_Real then
                        Is_Uns_C := Is_Unsigned_Scalar (LT, Use_PT);
                     end if;
                     declare
                        Cmp_Name : constant String := Rel_Cmp_Op (Op_Pos, Is_Real => Is_Real, Is_Uns => Is_Uns_C);
                     begin
                        Emit_Inst (Ctx.E, Out_R & " = " & Cmp_Name & "." & Use_PT & " " & Use_L & ", " & Use_R);
                     end;
                  end;
               when 13 | 14 | 15 => -- +, -, *
                  declare
                     Base_Op : constant String :=
                       Sel_Str (Op_Pos = 13, "add", Sel_Str (Op_Pos = 14, "sub", "mul"));
                     No_Ovf  : Boolean := False;
                  begin
                     if Is_Real then
                        Emit_Inst (Ctx.E, Out_R & " = f" & Base_Op & "." & Use_PT & " " & Use_L & ", " & Use_R);
                     elsif Ctx.Enable_Checks then
                        if not Is_Fixed_Type (LT) and then not Is_Fixed_Type (R_V.Ada_Type) then
                           declare
                              Ok1, Ok2     : Boolean;
                              L1, H1       : Integer_64;
                              L2, H2       : Integer_64;
                              Min_B, Max_B : Long_Integer;
                              Safe_Add_Lim : constant Integer_64 := 1_000_000_000_000;
                              Safe_Mul_Lim : constant Integer_64 := 2_000_000_000;
                           begin
                              Infer_Static_Int_Range (Ctx, A1_N, Ok1, L1, H1);
                              if Ok1 then
                                 Infer_Static_Int_Range (Ctx, A2_N, Ok2, L2, H2);
                                 if Ok2 then
                                    Cg_Expr_Scalar.Get_Pir_Int_Bounds (Use_PT, Is_Unsigned => False, Min_Val => Min_B, Max_Val => Max_B);
                                    if Op_Pos = 13
                                      and then L1 >= -Safe_Add_Lim and then H1 <= Safe_Add_Lim
                                      and then L2 >= -Safe_Add_Lim and then H2 <= Safe_Add_Lim
                                    then
                                       No_Ovf := (L1 + L2 >= Integer_64 (Min_B)) and then (H1 + H2 <= Integer_64 (Max_B));
                                    elsif Op_Pos = 14
                                      and then L1 >= -Safe_Add_Lim and then H1 <= Safe_Add_Lim
                                      and then L2 >= -Safe_Add_Lim and then H2 <= Safe_Add_Lim
                                    then
                                       No_Ovf := (L1 - H2 >= Integer_64 (Min_B)) and then (H1 - L2 <= Integer_64 (Max_B));
                                    elsif Op_Pos = 15
                                      and then L1 >= -Safe_Mul_Lim and then H1 <= Safe_Mul_Lim
                                      and then L2 >= -Safe_Mul_Lim and then H2 <= Safe_Mul_Lim
                                    then
                                       declare
                                          P1 : constant Integer_64 := L1 * L2;
                                          P2 : constant Integer_64 := L1 * H2;
                                          P3 : constant Integer_64 := H1 * L2;
                                          P4 : constant Integer_64 := H1 * H2;
                                          RLo : constant Integer_64 := Min_I64 (Min_I64 (P1, P2), Min_I64 (P3, P4));
                                          RHi : constant Integer_64 := Max_I64 (Max_I64 (P1, P2), Max_I64 (P3, P4));
                                       begin
                                          No_Ovf := (RLo >= Integer_64 (Min_B)) and then (RHi <= Integer_64 (Max_B));
                                       end;
                                    end if;
                                 end if;
                              end if;
                           end;
                        end if;
                        if No_Ovf then
                           Emit_Inst (Ctx.E, Out_R & " = " & Base_Op & "." & Use_PT & " " & Use_L & ", " & Use_R & " [unsafe_s]");
                        else
                           declare
                              Ovf : constant String := Next_Reg (Ctx.E, "ov");
                           begin
                              Emit_Inst (Ctx.E, Out_R & ", " & Ovf & " = " & Base_Op & "_ovf_s." & Use_PT & " " & Use_L & ", " & Use_R);
                              Emit_Check_Fail_If (Ctx, Ovf);
                           end;
                        end if;
                     else
                        Emit_Inst (Ctx.E, Out_R & " = " & Base_Op & "." & Use_PT & " " & Use_L & ", " & Use_R & " [unsafe_s]");
                     end if;
                  end;
               when 16 => -- /
                  if Is_Real then
                     -- RM 4.5.5(10)/4.10(4), ACVC C4A012A: universal_real division by zero always raises Numeric_Error.
                     -- Ordinary float types have Float'Machine_Overflows = False (RM 4.5.5(11), ACVC C45523A).
                     if Ctx.Enable_Checks and then not Is_Void_Tree (LT)
                       and then (KIND (Resolve_Type_Spec (LT)) = DN_UNIVERSAL_REAL
                                 or else KIND (Resolve_Type_Spec (LT)) = DN_ANY_REAL)
                     then
                        declare
                           Z : constant String := Next_Reg (Ctx.E, "fdz");
                        begin
                           Emit_Inst (Ctx.E, Z & " = fcmp_oeq." & Use_PT & " " & Use_R & ", 0.0");
                           Emit_Check_Fail_If (Ctx, Z);
                        end;
                     end if;
                     Emit_Inst (Ctx.E, Out_R & " = fdiv." & Use_PT & " " & Use_L & ", " & Use_R);
                  else
                     if Ctx.Enable_Checks then
                        declare
                           R_Has     : Boolean := False;
                           R_Lo, R_Hi : Integer_64 := 0;
                           Need_Zero : Boolean := True;
                           Need_M1   : Boolean := True;
                        begin
                           Infer_Static_Int_Range (Ctx, A2_N, R_Has, R_Lo, R_Hi);
                           if R_Has then
                              Need_Zero := (R_Lo <= 0 and then R_Hi >= 0);
                              Need_M1   := (R_Lo <= -1 and then R_Hi >= -1);
                           end if;
                           if Need_Zero and then Need_M1 then
                              declare
                                 Z   : constant String := Next_Reg (Ctx.E, "dz");
                                 Im  : constant String := Next_Reg (Ctx.E, "dm");
                                 M1  : constant String := Next_Reg (Ctx.E, "dm1");
                                 Ov  : constant String := Next_Reg (Ctx.E, "dov");
                                 Bad : constant String := Next_Reg (Ctx.E, "dbad");
                              begin
                                 Emit_Inst (Ctx.E, Z & " = cmp_eq." & Use_PT & " " & Use_R & ", 0");
                                 Emit_Inst (Ctx.E, Im & " = cmp_eq." & Use_PT & " " & Use_L & ", " & Img (Cg_Expr_Scalar.Min_Signed_For_Pir (Use_PT)));
                                 Emit_Inst (Ctx.E, M1 & " = cmp_eq." & Use_PT & " " & Use_R & ", -1");
                                 Emit_Inst (Ctx.E, Ov & " = and.i8 " & Im & ", " & M1);
                                 Emit_Inst (Ctx.E, Bad & " = or.i8 " & Z & ", " & Ov);
                                 Emit_Check_Fail_If (Ctx, Bad);
                              end;
                           elsif Need_Zero then
                              declare
                                 Z : constant String := Next_Reg (Ctx.E, "dz");
                              begin
                                 Emit_Inst (Ctx.E, Z & " = cmp_eq." & Use_PT & " " & Use_R & ", 0");
                                 Emit_Check_Fail_If (Ctx, Z);
                              end;
                           elsif Need_M1 then
                              declare
                                 Im : constant String := Next_Reg (Ctx.E, "dm");
                                 M1 : constant String := Next_Reg (Ctx.E, "dm1");
                                 Ov : constant String := Next_Reg (Ctx.E, "dov");
                              begin
                                 Emit_Inst (Ctx.E, Im & " = cmp_eq." & Use_PT & " " & Use_L & ", " & Img (Cg_Expr_Scalar.Min_Signed_For_Pir (Use_PT)));
                                 Emit_Inst (Ctx.E, M1 & " = cmp_eq." & Use_PT & " " & Use_R & ", -1");
                                 Emit_Inst (Ctx.E, Ov & " = and.i8 " & Im & ", " & M1);
                                 Emit_Check_Fail_If (Ctx, Ov);
                              end;
                           end if;
                        end;
                     end if;
                     Emit_Inst (Ctx.E, Out_R & " = div_s." & Use_PT & " " & Use_L & ", " & Use_R & " [unsafe]");
                  end if;
               when 17 => -- MOD
                  declare
                     Y_Val        : Integer_64 := 0;
                     Y_Ok         : Boolean := False;
                     Min_B, Max_B : Long_Integer;
                  begin
                     Eval_Static_Int_Ctx (Ctx, A2_N, Y_Val, Y_Ok);
                     Cg_Expr_Scalar.Get_Pir_Int_Bounds (Use_PT, Is_Unsigned => False, Min_Val => Min_B, Max_Val => Max_B);
                     if Y_Ok and then Y_Val > 0 and then Y_Val <= Integer_64 (Max_B) then
                        if Bit_And (To_U64 (Y_Val), To_U64 (Y_Val - 1)) = U64_Zero then
                           -- Positive power of 2: exact Ada mod in two's complement is a single bitwise AND
                           Emit_Inst (Ctx.E, Out_R & " = and." & Use_PT & " " & Use_L & ", " & Img (Long_Integer (Y_Val - 1)));
                        else
                           -- Positive non-power-of-2 constant: no zero check, simplified negative-remainder fixup
                           declare
                              Y_Reg : constant String := Emit_Int_Const (Ctx, Y_Val, Use_PT, "mc");
                              RemR  : constant String := Next_Reg (Ctx.E, "mr");
                              RNeg  : constant String := Next_Reg (Ctx.E, "mrn");
                              Sum   : constant String := Next_Reg (Ctx.E, "msum");
                           begin
                              Emit_Inst (Ctx.E, RemR & " = rem_s." & Use_PT & " " & Use_L & ", " & Y_Reg & " [wrap]");
                              Emit_Inst (Ctx.E, RNeg & " = cmp_lt_s." & Use_PT & " " & RemR & ", 0");
                              Emit_Inst (Ctx.E, Sum & " = add." & Use_PT & " " & RemR & ", " & Y_Reg);
                              Emit_Inst (Ctx.E, Out_R & " = select." & Use_PT & " " & RNeg & ", " & Sum & ", " & RemR);
                           end;
                        end if;
                     else
                        if Ctx.Enable_Checks then
                           declare
                              Z : constant String := Next_Reg (Ctx.E, "mz");
                           begin
                              Emit_Inst (Ctx.E, Z & " = cmp_eq." & Use_PT & " " & Use_R & ", 0");
                              Emit_Check_Fail_If (Ctx, Z);
                           end;
                        end if;
                        declare
                           RemR : constant String := Next_Reg (Ctx.E, "mr");
                           Nz   : constant String := Next_Reg (Ctx.E, "mnz");
                           RNeg : constant String := Next_Reg (Ctx.E, "mrn");
                           BNeg : constant String := Next_Reg (Ctx.E, "mbn");
                           Diff : constant String := Next_Reg (Ctx.E, "mdif");
                           Adj  : constant String := Next_Reg (Ctx.E, "madj");
                           Sum  : constant String := Next_Reg (Ctx.E, "msum");
                        begin
                           Emit_Inst (Ctx.E, RemR & " = rem_s." & Use_PT & " " & Use_L & ", " & Use_R & " [wrap]");
                           Emit_Inst (Ctx.E, Nz & " = cmp_ne." & Use_PT & " " & RemR & ", 0");
                           Emit_Inst (Ctx.E, RNeg & " = cmp_lt_s." & Use_PT & " " & RemR & ", 0");
                           Emit_Inst (Ctx.E, BNeg & " = cmp_lt_s." & Use_PT & " " & Use_R & ", 0");
                           Emit_Inst (Ctx.E, Diff & " = xor.i8 " & RNeg & ", " & BNeg);
                           Emit_Inst (Ctx.E, Adj & " = and.i8 " & Nz & ", " & Diff);
                           Emit_Inst (Ctx.E, Sum & " = add." & Use_PT & " " & RemR & ", " & Use_R);
                           Emit_Inst (Ctx.E, Out_R & " = select." & Use_PT & " " & Adj & ", " & Sum & ", " & RemR);
                        end;
                     end if;
                  end;
               when 18 => -- REM
                  if Ctx.Enable_Checks then
                     declare
                        R_Has      : Boolean := False;
                        R_Lo, R_Hi : Integer_64 := 0;
                     begin
                        Infer_Static_Int_Range (Ctx, A2_N, R_Has, R_Lo, R_Hi);
                        if not (R_Has and then (R_Lo > 0 or else R_Hi < 0)) then
                           declare
                              Z : constant String := Next_Reg (Ctx.E, "rz");
                           begin
                              Emit_Inst (Ctx.E, Z & " = cmp_eq." & Use_PT & " " & Use_R & ", 0");
                              Emit_Check_Fail_If (Ctx, Z);
                           end;
                        end if;
                     end;
                  end if;
                  Emit_Inst (Ctx.E, Out_R & " = rem_s." & Use_PT & " " & Use_L & ", " & Use_R & " [wrap]");
               when 20 => -- **
                  if not Is_Void_Tree (A2_N) and then Has_Static_Val (Safe_SM_Value (A2_N)) then
                     declare
                        EVal : constant Integer_64 := Eval_Int64 (Safe_SM_Value (A2_N));
                     begin
                        if EVal = 0 then
                           if Is_Real then
                              Emit_Inst (Ctx.E, Out_R & " = const." & Use_PT & " 1.0");
                           else
                              Emit_Inst (Ctx.E, Out_R & " = const." & Use_PT & " 1");
                           end if;
                           Res.Reg      := To_Unbounded_String (Out_R);
                           Res.Pir_Type := Op_PT;
                           return Res;
                        elsif EVal = 1 then
                           Res.Reg      := L_Reg;
                           Res.Pir_Type := Op_PT;
                           return Res;
                        elsif EVal = 2 then
                           if Is_Real then
                              Emit_Inst (Ctx.E, Out_R & " = fmul." & Use_PT & " " & Use_L & ", " & Use_L);
                           elsif Ctx.Enable_Checks then
                              declare
                                 Ovf : constant String := Next_Reg (Ctx.E, "ov");
                              begin
                                 Emit_Inst (Ctx.E, Out_R & ", " & Ovf & " = mul_ovf_s." & Use_PT & " " & Use_L & ", " & Use_L);
                                 Emit_Check_Fail_If (Ctx, Ovf);
                              end;
                           else
                              Emit_Inst (Ctx.E, Out_R & " = mul." & Use_PT & " " & Use_L & ", " & Use_L & " [unsafe_s]");
                           end if;
                           Res.Reg      := To_Unbounded_String (Out_R);
                           Res.Pir_Type := Op_PT;
                           return Res;
                        end if;
                     end;
                  end if;
                  -- 2 ** E -> exact shift left with inline range check (no @__ada_ipow call/setjmp!)
                  if not Is_Real and then not Is_Void_Tree (A1_N) and then not Is_Void_Tree (A2_N) then
                     declare
                        BVal   : Integer_64 := 0;
                        BOk    : Boolean := False;
                        E_Has  : Boolean := False;
                        E_Lo   : Integer_64 := 0;
                        E_Hi   : Integer_64 := 0;
                        Bits   : constant Natural := Int_Bits_Of_Pir (Use_PT);
                     begin
                        Eval_Static_Int_Ctx (Ctx, A1_N, BVal, BOk);
                        if BOk and then BVal = 2 and then Bits >= 8 then
                           Infer_Static_Int_Range (Ctx, A2_N, E_Has, E_Lo, E_Hi);
                           if (E_Has and then E_Lo >= 0 and then E_Hi <= Integer_64 (Bits - 2))
                             or else Ctx.Enable_Checks
                           then
                              declare
                                 R_PT   : constant String := To_String (R_V.Pir_Type);
                                 R_Uns  : constant Boolean := Is_Unsigned_Scalar (R_V.Ada_Type, R_PT);
                                 Max_Sh : constant String := Img (Bits - 2);
                              begin
                                 if not (E_Has and then E_Lo >= 0 and then E_Hi <= Integer_64 (Bits - 2)) then
                                    if R_Uns then
                                       declare
                                          HiB : constant String := Next_Reg (Ctx.E, "p2h");
                                       begin
                                          Emit_Inst (Ctx.E, HiB & " = cmp_gt_u." & R_PT & " " & To_String (R_V.Reg) & ", " & Max_Sh);
                                          Emit_Check_Fail_If (Ctx, HiB);
                                       end;
                                    else
                                       declare
                                          LoB : constant String := Next_Reg (Ctx.E, "p2l");
                                          HiB : constant String := Next_Reg (Ctx.E, "p2h");
                                          Bad : constant String := Next_Reg (Ctx.E, "p2b");
                                       begin
                                          Emit_Inst (Ctx.E, LoB & " = cmp_lt_s." & R_PT & " " & To_String (R_V.Reg) & ", 0");
                                          Emit_Inst (Ctx.E, HiB & " = cmp_gt_s." & R_PT & " " & To_String (R_V.Reg) & ", " & Max_Sh);
                                          Emit_Inst (Ctx.E, Bad & " = or.i8 " & LoB & ", " & HiB);
                                          Emit_Check_Fail_If (Ctx, Bad);
                                       end;
                                    end if;
                                 end if;
                                 declare
                                    E_Use : constant String :=
                                      Emit_Int_Convert (Ctx, To_String (R_V.Reg), R_PT, Use_PT, Is_Unsigned => R_Uns);
                                    One_R : constant String := Emit_Int_Const (Ctx, 1, Use_PT, "p2");
                                 begin
                                    Emit_Inst (Ctx.E, Out_R & " = shl." & Use_PT & " " & One_R & ", " & E_Use);
                                    Res.Reg      := To_Unbounded_String (Out_R);
                                    Res.Pir_Type := Op_PT;
                                    return Res;
                                 end;
                              end;
                           end if;
                        end if;
                     end;
                  end if;
                  declare
                     R_PT : constant String := To_String (R_V.Pir_Type);
                     E32  : Unbounded_String;
                     Chk  : constant String := A83_Strings.Sel_Str (Ctx.Enable_Checks, "1", "0");
                     RV   : Unbounded_String;
                  begin
                     if Ctx.Enable_Checks and then Int_Bits_Of_Pir (R_PT) > 32 then
                        Emit_I64_Bounds_Check (Ctx, To_String (R_V.Reg), "-2147483648", "2147483647");
                     end if;
                     E32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R_V.Reg), R_PT, "i32",
                       Is_Unsigned => Is_Unsigned_Scalar (R_V.Ada_Type, R_PT)));
                     if Is_Real then
                        -- Fast inline IEEE-754 path for 2.0 ** E in normal exponent range (no call/setjmp!)
                        declare
                           Base_N : TREE := A1_N;
                           Is_Two : Boolean := False;
                        begin
                           while not Is_Void_Tree (Base_N)
                             and then (KIND (Base_N) = DN_PARENTHESIZED
                                       or else KIND (Base_N) = DN_CONVERSION
                                       or else KIND (Base_N) = DN_QUALIFIED)
                           loop
                              Base_N := D (AS_EXP, Base_N);
                           end loop;
                           if not Is_Void_Tree (Base_N) and then KIND (Base_N) = DN_NUMERIC_LITERAL
                             and then not Is_Void_Tree (D (SM_VALUE, Base_N))
                           then
                              if Eval_Float64 (D (SM_VALUE, Base_N)) = 2.0 then
                                 Is_Two := True;
                              end if;
                           end if;
                           if Is_Two and then (Use_PT = "f32" or else Use_PT = "f64") then
                              declare
                                 ELo   : constant String := Sel_Str (Use_PT = "f32", "-126", "-1022");
                                 EHi   : constant String := Sel_Str (Use_PT = "f32", "127", "1023");
                                 C1    : constant String := Next_Reg (Ctx.E, "fp2l");
                                 C2    : constant String := Next_Reg (Ctx.E, "fp2h");
                                 OkC   : constant String := Next_Reg (Ctx.E, "fp2k");
                                 LF    : constant String := Next_Label (Ctx.E, "fp2f");
                                 LS    : constant String := Next_Label (Ctx.E, "fp2s");
                                 LD    : constant String := Next_Label (Ctx.E, "fp2d");
                                 ResR  : constant String := Next_Reg (Ctx.E, "fp2r");
                              begin
                                 Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i32 " & To_String (E32) & ", " & ELo);
                                 Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i32 " & To_String (E32) & ", " & EHi);
                                 Emit_Inst (Ctx.E, OkC & " = and.i8 " & C1 & ", " & C2);
                                 Emit_Term (Ctx.E, "br " & OkC & ", " & LF & ", " & LS);
                                 Emit_Label (Ctx.E, LF);
                                 if Use_PT = "f32" then
                                    declare
                                       EB : constant String := Next_Reg (Ctx.E, "fp2b");
                                       ES : constant String := Next_Reg (Ctx.E, "fp2sh");
                                       FV : constant String := Next_Reg (Ctx.E, "fp2v");
                                    begin
                                       Emit_Inst (Ctx.E, EB & " = add.i32 " & To_String (E32) & ", 127");
                                       Emit_Inst (Ctx.E, ES & " = shl.i32 " & EB & ", 23");
                                       Emit_Inst (Ctx.E, FV & " = bitcast.f32 " & ES);
                                       Emit_Term (Ctx.E, "jmp " & LD & "(" & FV & ")");
                                    end;
                                 else
                                    declare
                                       EB  : constant String := Next_Reg (Ctx.E, "fp2b");
                                       EB6 : constant String := Next_Reg (Ctx.E, "fp2e");
                                       ES  : constant String := Next_Reg (Ctx.E, "fp2sh");
                                       FV  : constant String := Next_Reg (Ctx.E, "fp2v");
                                    begin
                                       Emit_Inst (Ctx.E, EB & " = add.i32 " & To_String (E32) & ", 1023");
                                       Emit_Inst (Ctx.E, EB6 & " = zext.i64 " & EB);
                                       Emit_Inst (Ctx.E, ES & " = shl.i64 " & EB6 & ", 52");
                                       Emit_Inst (Ctx.E, FV & " = bitcast.f64 " & ES);
                                       Emit_Term (Ctx.E, "jmp " & LD & "(" & FV & ")");
                                    end;
                                 end if;
                                 Emit_Label (Ctx.E, LS);
                                 if Use_PT = "f32" then
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_fpow_f32", Use_L & ", " & To_String (E32), "f32", RV);
                                 else
                                    Emit_Call_Or_Invoke (Ctx, "@__ada_fpow_f64", Use_L & ", " & To_String (E32), "f64", RV);
                                 end if;
                                 Emit_Term (Ctx.E, "jmp " & LD & "(" & To_String (RV) & ")");
                                 Emit_Label (Ctx.E, LD, ResR & ": " & Use_PT);
                                 Res.Reg      := To_Unbounded_String (ResR);
                                 Res.Pir_Type := Op_PT;
                                 return Res;
                              end;
                           end if;
                        end;
                        if Use_PT = "f32" then
                           Emit_Call_Or_Invoke (Ctx, "@__ada_fpow_f32", Use_L & ", " & To_String (E32), "f32", RV);
                        else
                           Emit_Call_Or_Invoke (Ctx, "@__ada_fpow_f64", Use_L & ", " & To_String (E32), "f64", RV);
                        end if;
                        Res.Reg      := RV;
                        Res.Pir_Type := Op_PT;
                        return Res;
                     else
                        if Use_PT = "i64" then
                           Emit_Call_Or_Invoke (Ctx, "@__ada_ipow_i64", Use_L & ", " & To_String (E32) & ", " & Chk, "i64", RV);
                           Res.Reg := RV;
                        else
                           declare
                              L32 : constant String := Emit_Int_Convert (Ctx, Use_L, Use_PT, "i32");
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ipow_i32", L32 & ", " & To_String (E32) & ", " & Chk, "i32", RV);
                              if Ctx.Enable_Checks and then Use_PT /= "i32" then
                                 Emit_Range_Check (Ctx, To_String (RV), "i32", Subst_Base_Type (Ctx, Res_Type));
                              end if;
                              Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RV), "i32", Use_PT));
                           end;
                        end if;
                        Res.Pir_Type := Op_PT;
                        return Res;
                     end if;
                  end;
               when others =>
                  Emit_Inst (Ctx.E, Out_R & " = const.i32 0");
            end case;

            Res.Reg := To_Unbounded_String (Out_R);
            if Op_Pos in 7 .. 12 then
               Res.Pir_Type := To_Unbounded_String ("i8");
            else
               Res.Pir_Type := Op_PT;
            end if;
            return Res;
         end;
      end;
   end Emit_Scalar_Binary_Op;

   -- Contextual target types for universal/fixed binary operands before Emit_Expr
   procedure Resolve_Binary_Operand_Targets
     (Ctx      : Context;
      Op_Pos   : Integer;
      A1_N     : TREE;
      A2_N     : TREE;
      Res_Type : TREE;
      T_A1     : out TREE;
      T_A2     : out TREE)
   is
      E1_T : constant TREE := Safe_Exp_Type (Ctx, A1_N, Exclude_Name_Op => True);
      E2_T : constant TREE := Safe_Exp_Type (Ctx, A2_N, Exclude_Name_Op => True);

      function Is_Univ_Int (T : TREE) return Boolean is
         R : constant TREE := Resolve_Type_Spec (T);
      begin
         return not Is_Void_Tree (R)
           and then (KIND (R) = DN_UNIVERSAL_INTEGER or else KIND (R) = DN_ANY_INTEGER);
      end Is_Univ_Int;
   begin
      T_A1 := CONST_VOID;
      T_A2 := CONST_VOID;
      if Is_Fixed_Type (Res_Type) and then Op_Pos in 13 .. 16 then
         if not Is_Integer_Type (E1_T) then T_A1 := Res_Type; end if;
         if not Is_Integer_Type (E2_T) then T_A2 := Res_Type; end if;
      elsif Op_Pos in 7 .. 12 then
         if Is_Fixed_Type (E2_T) and then not Is_Fixed_Type (E1_T) then T_A1 := E2_T; end if;
         if Is_Fixed_Type (E1_T) and then not Is_Fixed_Type (E2_T) then T_A2 := E1_T; end if;
         if Is_Discrete_Type (E2_T) and then Is_Univ_Int (E1_T) then
            T_A1 := Subst_Base_Type (Ctx, E2_T);
         end if;
         if Is_Discrete_Type (E1_T) and then Is_Univ_Int (E2_T) then
            T_A2 := Subst_Base_Type (Ctx, E1_T);
         end if;
         if Is_Float_Type (E2_T) and then not Is_Void_Tree (E1_T) and then KIND (Resolve_Type_Spec (E1_T)) = DN_UNIVERSAL_REAL then
            T_A1 := Subst_Base_Type (Ctx, E2_T);
         end if;
         if Is_Float_Type (E1_T) and then not Is_Void_Tree (E2_T) and then KIND (Resolve_Type_Spec (E2_T)) = DN_UNIVERSAL_REAL then
            T_A2 := Subst_Base_Type (Ctx, E1_T);
         end if;
      elsif Op_Pos in 13 .. 18 and then Is_Integer_Type (Res_Type) then
         if Is_Univ_Int (E1_T) then
            T_A1 := Subst_Base_Type (Ctx, Res_Type);
         end if;
         if Is_Univ_Int (E2_T) then
            T_A2 := Subst_Base_Type (Ctx, Res_Type);
         end if;
      elsif Op_Pos in 13 .. 16 and then Is_Float_Type (Res_Type) then
         if not Is_Void_Tree (E1_T) and then KIND (Resolve_Type_Spec (E1_T)) = DN_UNIVERSAL_REAL then
            T_A1 := Subst_Base_Type (Ctx, Res_Type);
         end if;
         if not Is_Void_Tree (E2_T) and then KIND (Resolve_Type_Spec (E2_T)) = DN_UNIVERSAL_REAL then
            T_A2 := Subst_Base_Type (Ctx, Res_Type);
         end if;
      elsif Op_Pos = 20 then
         if Is_Integer_Type (Res_Type) and then Is_Univ_Int (E1_T) then
            T_A1 := Subst_Base_Type (Ctx, Res_Type);
         elsif Is_Float_Type (Res_Type) and then not Is_Void_Tree (E1_T)
           and then KIND (Resolve_Type_Spec (E1_T)) = DN_UNIVERSAL_REAL
         then
            T_A1 := Subst_Base_Type (Ctx, Res_Type);
         end if;
      end if;
   end Resolve_Binary_Operand_Targets;

   -- Hardware FMA contraction helper: match non-static f32/f64 built-in multiply A*B
   procedure Match_Float_Mul_Node
     (Ctx     : Context;
      N       : TREE;
      F_PT    : String;
      M1, M2  : out TREE;
      Matched : out Boolean)
   is
      FN_Def : TREE;
      MT     : TREE;
      NP     : TREE;
      MPL    : SEQ_TYPE;
      P1, P2 : TREE := CONST_VOID;
   begin
      M1      := CONST_VOID;
      M2      := CONST_VOID;
      Matched := False;
      if Is_Void_Tree (N) or else KIND (N) /= DN_FUNCTION_CALL
        or else Has_Static_Val (Safe_SM_Value (N))
      then
         return;
      end if;
      FN_Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, N))));
      if Is_Void_Tree (FN_Def) or else KIND (FN_Def) /= DN_BLTN_OPERATOR_ID
        or else DI (SM_OPERATOR, FN_Def) /= 15
      then
         return;
      end if;
      MT := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, N));
      if Is_Void_Tree (MT) or else not Is_Float_Type (MT) or else Is_Fixed_Type (MT) then
         return;
      end if;
      if To_String (Get_Type_Info (Ctx, MT).Pir_Type) /= F_PT then
         return;
      end if;
      NP := D (SM_NORMALIZED_PARAM_S, N);
      if not Is_Void_Tree (NP) and then not IS_EMPTY (LIST (NP)) then
         MPL := LIST (NP);
      else
         MPL := LIST (D (AS_GENERAL_ASSOC_S, N));
      end if;
      if not IS_EMPTY (MPL) then POP (MPL, P1); end if;
      if not IS_EMPTY (MPL) then POP (MPL, P2); end if;
      if not Is_Void_Tree (P1) and then (KIND (P1) = DN_ASSOC or else KIND (P1) = DN_NAMED) then
         P1 := D (AS_EXP, P1);
      end if;
      if not Is_Void_Tree (P2) and then (KIND (P2) = DN_ASSOC or else KIND (P2) = DN_NAMED) then
         P2 := D (AS_EXP, P2);
      end if;
      if Is_Void_Tree (P1) or else Is_Void_Tree (P2) then
         return;
      end if;
      if Is_Fixed_Type (Safe_Exp_Type (Ctx, P1, Exclude_Name_Op => True))
        or else Is_Fixed_Type (Safe_Exp_Type (Ctx, P2, Exclude_Name_Op => True))
      then
         return;
      end if;
      M1      := P1;
      M2      := P2;
      Matched := True;
   end Match_Float_Mul_Node;

   function Real_Op_Target_Type (Ctx : Context; N : TREE; Res_Type : TREE) return TREE is
      ET : constant TREE := Safe_Exp_Type (Ctx, N, Exclude_Name_Op => True);
   begin
      if not Is_Void_Tree (ET) and then KIND (Resolve_Type_Spec (ET)) = DN_UNIVERSAL_REAL then
         return Subst_Base_Type (Ctx, Res_Type);
      end if;
      return CONST_VOID;
   end Real_Op_Target_Type;

   -- Emit a built-in operator call (from DN_BLTN_OPERATOR_ID)
   function Emit_Builtin_Op
     (Ctx        : Context;
      Op_Id      : TREE;
      Param_List : SEQ_TYPE;
      Res_Type   : TREE) return Expr_Val
   is
      -- Matches PRENAME.OP_CLASS order:
      -- 0:and, 1:or, 2:xor, 3:not, 4:u+, 5:u-, 6:abs,
      -- 7:=, 8:/=, 9:<, 10:<=, 11:>, 12:>=,
      -- 13:+, 14:-, 15:*, 16:/, 17:mod, 18:rem, 19:&, 20:**
      Op_Pos : constant Integer := DI (SM_OPERATOR, Op_Id);
      PL     : SEQ_TYPE := Param_List;
      A1_N   : TREE := CONST_VOID;
      A2_N   : TREE := CONST_VOID;
      T_A1   : TREE;
      T_A2   : TREE;
   begin
      if not IS_EMPTY (PL) then
         POP (PL, A1_N);
      end if;
      if not IS_EMPTY (PL) then
         POP (PL, A2_N);
      end if;

      if Op_Pos in 3 .. 6 then
         return Emit_Unary_Op (Ctx, Op_Pos, A1_N, Res_Type);
      elsif Op_Pos = 19 then
         return Emit_Concat_Op (Ctx, A1_N, A2_N, Res_Type);
      end if;

      -- Hardware FMA contraction for single-expression a*b +/- c and c +/- a*b on f32/f64
      if Ctx.Has_Hw_Fma and then (Op_Pos = 13 or else Op_Pos = 14)
        and then Is_Float_Type (Res_Type) and then not Is_Fixed_Type (Res_Type)
      then
         declare
            RTI     : constant Type_Info := Get_Type_Info (Ctx, Res_Type);
            F_PT    : constant String := To_String (RTI.Pir_Type);
            M1, M2  : TREE := CONST_VOID;
            LHS_Mul : Boolean := False;
            RHS_Mul : Boolean := False;
         begin
            if F_PT = "f32" or else F_PT = "f64" then
               Match_Float_Mul_Node (Ctx, A1_N, F_PT, M1, M2, LHS_Mul);
               if not LHS_Mul then
                  Match_Float_Mul_Node (Ctx, A2_N, F_PT, M1, M2, RHS_Mul);
               end if;
               if LHS_Mul or else RHS_Mul then
                  declare
                     VA, VB, VC : Expr_Val;
                     AR, BR, CR : Unbounded_String;
                     Out_R      : constant String := Next_Reg (Ctx.E, "fma");
                     Res        : Expr_Val;
                  begin
                     if LHS_Mul then
                        VA := Emit_Expr (Ctx, M1, Real_Op_Target_Type (Ctx, M1, Res_Type));
                        VB := Emit_Expr (Ctx, M2, Real_Op_Target_Type (Ctx, M2, Res_Type));
                        VC := Emit_Expr (Ctx, A2_N, Real_Op_Target_Type (Ctx, A2_N, Res_Type));
                     else
                        VC := Emit_Expr (Ctx, A1_N, Real_Op_Target_Type (Ctx, A1_N, Res_Type));
                        VA := Emit_Expr (Ctx, M1, Real_Op_Target_Type (Ctx, M1, Res_Type));
                        VB := Emit_Expr (Ctx, M2, Real_Op_Target_Type (Ctx, M2, Res_Type));
                     end if;
                     AR := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (VA.Reg), To_String (VA.Pir_Type), F_PT));
                     BR := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (VB.Reg), To_String (VB.Pir_Type), F_PT));
                     CR := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (VC.Reg), To_String (VC.Pir_Type), F_PT));
                     if Op_Pos = 14 then
                        declare
                           Neg_R : constant String := Next_Reg (Ctx.E, "fmn");
                        begin
                           if LHS_Mul then
                              Emit_Inst (Ctx.E, Neg_R & " = fneg." & F_PT & " " & To_String (CR));
                              CR := To_Unbounded_String (Neg_R);
                           else
                              Emit_Inst (Ctx.E, Neg_R & " = fneg." & F_PT & " " & To_String (AR));
                              AR := To_Unbounded_String (Neg_R);
                           end if;
                        end;
                     end if;
                     Emit_Inst (Ctx.E, Out_R & " = fma." & F_PT & " " & To_String (AR) & ", " & To_String (BR) & ", " & To_String (CR));
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Out_R);
                     Res.Pir_Type := RTI.Pir_Type;
                     Res.Ada_Type := Res_Type;
                     Res.Align    := RTI.Align;
                     return Res;
                  end;
               end if;
            end if;
         end;
      end if;

      Resolve_Binary_Operand_Targets (Ctx, Op_Pos, A1_N, A2_N, Res_Type, T_A1, T_A2);
      declare
         L   : constant Expr_Val := Emit_Expr (Ctx, A1_N, T_A1);
         R_V : constant Expr_Val := Emit_Expr (Ctx, A2_N, T_A2);
         LT  : constant TREE := Subst_Resolve_Type (Ctx, L.Ada_Type);
      begin
         if (Op_Pos = 7 or else Op_Pos = 8) and then (L.Kind = EK_Addr or else L.Kind = EK_Slice) then
            return Emit_Composite_Eq (Ctx, Op_Pos, L, R_V, LT, Res_Type);
         elsif Op_Pos in 0 .. 2 and then (Is_Array_Type (LT) or else Is_Array_Type (Res_Type)) then
            return Emit_Bool_Array_Logic_Op (Ctx, Op_Pos, L, R_V, Is_Unary => False, Res_Type => Res_Type);
         elsif Op_Pos in 9 .. 12 and then Is_Array_Type (LT) then
            return Emit_Array_Rel_Op (Ctx, Op_Pos, L, R_V, LT, Res_Type);
         else
            return Emit_Scalar_Binary_Op (Ctx, Op_Pos, A1_N, A2_N, L, R_V, LT, Res_Type);
         end if;
      end;
   end Emit_Builtin_Op;

end Cg_Expr_Ops;
