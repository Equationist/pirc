-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Subprogram calls: direct, nested static-link, dispatching (tagged vtable),
-- indirect (access-to-subprogram), protected subprogram/entry calls,
-- task entry calls, C-ABI Import/Export, and predefined RTL intrinsics.

with Ada.Containers.Vectors;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Attrs;
with A95_CG_Expr.Composite;
with A95_Sem;
with A95_Sem.Types;
with A95_Univ;
with Asis;
with Asis.Store; use Asis.Store;
with Pir_Emit;

package body A95_CG_Expr.Call is

   use A95_Sem;
   use A95_Sem.Types;
   use type Ada.Containers.Count_Type;
   use type A95_Univ.Static_Val_Kind;
   use all type Asis.Element_Kinds;
   use all type Asis.Declaration_Kinds;
   use all type Asis.Definition_Kinds;
   use all type Asis.Constraint_Kinds;
   use all type Asis.Type_Kinds;
   use all type Asis.Mode_Kinds;
   use all type Asis.Trait_Kinds;
   use all type Asis.Expression_Kinds;
   use all type Asis.Statement_Kinds;

   package Str_Vecs is new Ada.Containers.Vectors (Positive, Unbounded_String);

   -- =========================================================================
   -- Internal Helpers: Formal/Actual Matching & Type Introspection
   -- =========================================================================

   type Formal_Param is record
      Def_Name   : Node_Id := Nil_Node_Id;
      Param_Spec : Node_Id := Nil_Node_Id;
      Param_Type : Node_Id := Nil_Node_Id;
      Mode       : Asis.Mode_Kinds := A_Default_In_Mode;
      Is_Access  : Boolean := False;
      Default_E  : Node_Id := Nil_Node_Id;
      Actual_E   : Node_Id := Nil_Node_Id;
   end record;

   package Formal_Vecs is new Ada.Containers.Vectors (Positive, Formal_Param);

   type Copy_Out_Item is record
      Dst_Addr         : Unbounded_String;
      Tmp_Addr         : Unbounded_String;
      Dst_Type         : Node_Id := Nil_Node_Id;
      Src_Type         : Node_Id := Nil_Node_Id;
      Dst_Pir          : Unbounded_String;
      Src_Pir          : Unbounded_String;
      Dst_Aln          : Natural := 4;
      Src_Aln          : Natural := 4;
      Is_Bitfield      : Boolean := False;
      Bit_Off          : Natural := 0;
      Bit_Size         : Natural := 0;
      Field_Span_Bytes : Natural := 0;
      Is_Bit_Packed    : Boolean := False;
      Bit_Idx_Reg      : Unbounded_String;
      Is_Composite_Rep : Boolean := False;
      Is_Packed_Slice  : Boolean := False;
      Slice_Len_Reg    : Unbounded_String;
      Has_Acc_Constr   : Boolean := False;
      Acc_NDims        : Natural := 0;
      Acc_Lo_Regs      : Str_Array;
      Acc_Hi_Regs      : Str_Array;
      Conv_Chain       : Node_Vecs.Vector;
   end record;

   package Call_CopyOut_Vecs is new Ada.Containers.Vectors (Positive, Copy_Out_Item);

   function Strip_At (S : String) return String is
   begin
      if S'Length > 0 and then S (S'First) = '@' then
         return S (S'First + 1 .. S'Last);
      end if;
      return S;
   end Strip_At;

   function Resolve_Type_Mark (Mark : Node_Id) return Node_Id is
      M : Node_Id := Mark;
   begin
      if not Node_Valid (M) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (M);
      begin
         if R.Elem_Kind = A_Definition and then R.Def_Kind = A_Subtype_Indication then
            if Node_Valid (R.Sem_Type) then
               return R.Sem_Type;
            end if;
            M := R.C1;
         end if;
      end;
      if not Node_Valid (M) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (M);
      begin
         if R.Elem_Kind = A_Declaration then
            return M;
         elsif Node_Valid (R.Sem_Type) then
            return R.Sem_Type;
         elsif Node_Valid (R.Sem_Def) then
            return Decl_Of_Def_Name (R.Sem_Def);
         elsif R.Elem_Kind = An_Expression and then R.Expr_Kind = A_Selected_Component
           and then Node_Valid (R.C2)
         then
            declare
               SR : constant Node_Rec := Get_Node (R.C2);
            begin
               if Node_Valid (SR.Sem_Type) then
                  return SR.Sem_Type;
               elsif Node_Valid (SR.Sem_Def) then
                  return Decl_Of_Def_Name (SR.Sem_Def);
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Resolve_Type_Mark;

   -- Peel outer parentheses and A_Type_Conversion nodes from an out / in out actual,
   -- recording each intermediate conversion target type from outermost to innermost.
   procedure Peel_View_Conversions
     (Act_E      : Node_Id;
      Inner_E    : out Node_Id;
      Conv_Types : out Node_Vecs.Vector)
   is
      Cur : Node_Id := Act_E;
   begin
      Conv_Types.Clear;
      while Node_Valid (Cur) loop
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            if R.Elem_Kind = An_Expression and then R.Expr_Kind = A_Parenthesized_Expression then
               Cur := R.C1;
            elsif R.Elem_Kind = An_Expression and then R.Expr_Kind = A_Type_Conversion then
               declare
                  Tgt_T : constant Node_Id := Resolve_Type_Mark (R.C1);
               begin
                  if Node_Valid (Tgt_T) then
                     Conv_Types.Append (Tgt_T);
                  elsif Node_Valid (R.Sem_Type) then
                     Conv_Types.Append (R.Sem_Type);
                  end if;
               end;
               Cur := R.C2;
            else
               exit;
            end if;
         end;
      end loop;
      Inner_E := Cur;
   end Peel_View_Conversions;

   -- Load a scalar value from an LValue, handling bit-packed arrays, record bitfields
   -- (including 9-byte spans and float bitfields), and unaligned components.
   function Emit_Load_Scalar_From_LValue
     (Ctx : in out Context;
      LV  : Expr_Val;
      LTI : Type_Info) return String
   is
      LPir : constant String := To_String (LTI.Pir_Type);
   begin
      if LV.Is_Bit_Packed and then Length (LV.Bit_Idx_Reg) > 0 then
         declare
            Byte_Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "bidx");
            Bit_Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "boff");
            Bit_Off8 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bo8");
            Bp       : constant String := Pir_Emit.Next_Reg (Ctx.E, "bptr");
            Bv       : constant String := Pir_Emit.Next_Reg (Ctx.E, "bval");
            Sh       : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsh");
            Bit      : constant String := Pir_Emit.Next_Reg (Ctx.E, "bit");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Byte_Idx & " = shr.i64 " & To_String (LV.Bit_Idx_Reg) & ", 3");
            Pir_Emit.Emit_Inst (Ctx.E, Bit_Off & " = and.i64 " & To_String (LV.Bit_Idx_Reg) & ", 7");
            Pir_Emit.Emit_Inst (Ctx.E, Bit_Off8 & " = trunc.i8 " & Bit_Off);
            Pir_Emit.Emit_Inst (Ctx.E, Bp & " = ptr_add.i64 " & To_String (LV.Reg) & ", " & Byte_Idx);
            Pir_Emit.Emit_Inst (Ctx.E, Bv & " = load.i8 " & Bp & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, Sh & " = shr.i8 " & Bv & ", " & Bit_Off8);
            Pir_Emit.Emit_Inst (Ctx.E, Bit & " = and.i8 " & Sh & ", 1");
            if LPir = "i8" then
               return Bit;
            else
               return Emit_Int_Convert (Ctx, Bit, "i8", LPir, True);
            end if;
         end;
      elsif LV.Is_Bitfield then
         declare
            Eff_Bits : constant Natural     := (if LV.Bit_Size >= 64 then 64 elsif LV.Bit_Size = 0 then 1 else LV.Bit_Size);
            Mask     : constant Unsigned_64 :=
              (if Eff_Bits >= 64 then Unsigned_64'Last else Shift_Left (Unsigned_64 (1), Eff_Bits) - 1);
            Mask_I64 : constant Integer_64  :=
              (if Eff_Bits >= 64 then -1 else Integer_64 (Mask));
            Msk_R    : constant String      := Emit_Int_Const (Ctx, Mask_I64, "i64", "bfm");
            Eff_Span : constant Natural     :=
              Natural'Max (LV.Field_Span_Bytes, (LV.Bit_Off + Eff_Bits + 7) / 8);
            Val64    : Unbounded_String;
            Need_Sxt : Boolean := not LTI.Is_Unsigned and then not LTI.Is_Float;
         begin
            if Need_Sxt and then Ctx.Sem /= null and then Node_Valid (LV.Ada_Type) and then Has_Sem (LV.Ada_Type) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, LV.Ada_Type);
               begin
                  if SI.Has_Static_Lo then
                     if SI.Static_Lo.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val) then
                        Need_Sxt := A95_Univ.To_I64 (SI.Static_Lo.Int_Val) < 0;
                     elsif SI.Static_Lo.Kind = A95_Univ.SV_Enum then
                        Need_Sxt := False;
                     end if;
                  end if;
               end;
            end if;

            if Eff_Span > 8 and then LV.Bit_Off > 0 then
               declare
                  Lo64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfl64");
                  Hi_P : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfhp");
                  Hi_B : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfhb");
                  Hi64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfh64");
                  Sh_L : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfsl");
                  Sh_H : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfsh");
                  Comb : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfcb");
                  V_M  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfv");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Lo64 & " = load.i64 " & To_String (LV.Reg) & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Hi_P & " = ptr_add.i64 " & To_String (LV.Reg) & ", 8");
                  Pir_Emit.Emit_Inst (Ctx.E, Hi_B & " = load.i8 " & Hi_P & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Hi64 & " = zext.i64 " & Hi_B);
                  Pir_Emit.Emit_Inst (Ctx.E, Sh_L & " = shr.i64 " & Lo64 & ", " & Pir_Emit.Img (LV.Bit_Off));
                  Pir_Emit.Emit_Inst (Ctx.E, Sh_H & " = shl.i64 " & Hi64 & ", " & Pir_Emit.Img (64 - LV.Bit_Off));
                  Pir_Emit.Emit_Inst (Ctx.E, Comb & " = or.i64 " & Sh_L & ", " & Sh_H);
                  if Eff_Bits < 64 then
                     Pir_Emit.Emit_Inst (Ctx.E, V_M & " = and.i64 " & Comb & ", " & Msk_R);
                     Val64 := To_Unbounded_String (V_M);
                  else
                     Val64 := To_Unbounded_String (Comb);
                  end if;
               end;
            else
               declare
                  Raw64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfr");
                  Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfsh");
                  V_M   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfv");
               begin
                  if Eff_Span <= 1 then
                     declare
                        B : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfb");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, B & " = load.i8 " & To_String (LV.Reg) & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & B);
                     end;
                  elsif Eff_Span <= 2 then
                     declare
                        H : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfh");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, H & " = load.i16 " & To_String (LV.Reg) & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & H);
                     end;
                  elsif Eff_Span <= 4 then
                     declare
                        W : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfw");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, W & " = load.i32 " & To_String (LV.Reg) & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & W);
                     end;
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = load.i64 " & To_String (LV.Reg) & ", align 1");
                  end if;
                  if LV.Bit_Off > 0 then
                     Pir_Emit.Emit_Inst (Ctx.E, Sh & " = shr.i64 " & Raw64 & ", " & Pir_Emit.Img (LV.Bit_Off));
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, Sh & " = add.i64 " & Raw64 & ", 0");
                  end if;
                  if Eff_Bits < 64 then
                     Pir_Emit.Emit_Inst (Ctx.E, V_M & " = and.i64 " & Sh & ", " & Msk_R);
                     Val64 := To_Unbounded_String (V_M);
                  else
                     Val64 := To_Unbounded_String (Sh);
                  end if;
               end;
            end if;

            if LTI.Is_Float then
               declare
                  BC : constant String := Pir_Emit.Next_Reg (Ctx.E, "bff");
               begin
                  if LPir = "f32" then
                     declare
                        I32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfi32");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, I32 & " = trunc.i32 " & To_String (Val64));
                        Pir_Emit.Emit_Inst (Ctx.E, BC & " = bitcast.f32 " & I32);
                     end;
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, BC & " = bitcast.f64 " & To_String (Val64));
                  end if;
                  return BC;
               end;
            end if;

            if Eff_Bits < 64 and then Need_Sxt then
               declare
                  S_Amt : constant Natural := 64 - Eff_Bits;
                  Sl    : constant String  := Pir_Emit.Next_Reg (Ctx.E, "bfsl");
                  Sr    : constant String  := Pir_Emit.Next_Reg (Ctx.E, "bfsr");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Sl & " = shl.i64 " & To_String (Val64) & ", " & Pir_Emit.Img (S_Amt));
                  Pir_Emit.Emit_Inst (Ctx.E, Sr & " = sar.i64 " & Sl & ", " & Pir_Emit.Img (S_Amt));
                  Val64 := To_Unbounded_String (Sr);
               end;
            end if;
            return Emit_Int_Convert (Ctx, To_String (Val64), "i64", LPir, LTI.Is_Unsigned);
         end;
      else
         declare
            Cur_V : constant String  := Pir_Emit.Next_Reg (Ctx.E, "cin");
            Aln   : constant Natural := Natural'Max (1, Natural'Min (Natural'Max (1, LV.Align), Natural'Max (1, LTI.Align)));
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Cur_V & " = load." & LPir & " " & To_String (LV.Reg) & ", align " & Pir_Emit.Img (Aln));
            return Cur_V;
         end;
      end if;
   end Emit_Load_Scalar_From_LValue;

   -- Store a scalar value back into an LValue, handling bit-packed arrays, record bitfields,
   -- and plain / unaligned targets.
   procedure Emit_Store_Scalar_To_LValue
     (Ctx           : in out Context;
      Dst_Addr      : String;
      Dst_Pir       : String;
      Dst_Aln       : Natural;
      Val_Reg       : String;
      Is_Bitfield   : Boolean;
      Bit_Off       : Natural;
      Bit_Size      : Natural;
      Span_Bytes    : Natural;
      Is_Bit_Packed : Boolean;
      Bit_Idx_Reg   : String)
   is
   begin
      if Is_Bit_Packed and then Bit_Idx_Reg'Length > 0 then
         declare
            Bit_I8   : constant String :=
              (if Dst_Pir = "i8" then Val_Reg
               else Emit_Int_Convert (Ctx, Val_Reg, Dst_Pir, "i8", True));
            Byte_Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "bidx");
            B_Off    : constant String := Pir_Emit.Next_Reg (Ctx.E, "boff");
            B_Off8   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bo8");
            Bp       : constant String := Pir_Emit.Next_Reg (Ctx.E, "bptr");
            Old_B    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bold");
            Mask     : constant String := Pir_Emit.Next_Reg (Ctx.E, "bmsk");
            Inv_Mask : constant String := Pir_Emit.Next_Reg (Ctx.E, "bimsk");
            Cleared  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bclr");
            Clean_V  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bv1");
            Sh_V     : constant String := Pir_Emit.Next_Reg (Ctx.E, "bshv");
            New_B    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bnew");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Byte_Idx & " = shr.i64 " & Bit_Idx_Reg & ", 3");
            Pir_Emit.Emit_Inst (Ctx.E, B_Off & " = and.i64 " & Bit_Idx_Reg & ", 7");
            Pir_Emit.Emit_Inst (Ctx.E, B_Off8 & " = trunc.i8 " & B_Off);
            Pir_Emit.Emit_Inst (Ctx.E, Bp & " = ptr_add.i64 " & Dst_Addr & ", " & Byte_Idx);
            Pir_Emit.Emit_Inst (Ctx.E, Old_B & " = load.i8 " & Bp & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, Mask & " = shl.i8 1, " & B_Off8);
            Pir_Emit.Emit_Inst (Ctx.E, Inv_Mask & " = not.i8 " & Mask);
            Pir_Emit.Emit_Inst (Ctx.E, Cleared & " = and.i8 " & Old_B & ", " & Inv_Mask);
            Pir_Emit.Emit_Inst (Ctx.E, Clean_V & " = and.i8 " & Bit_I8 & ", 1");
            Pir_Emit.Emit_Inst (Ctx.E, Sh_V & " = shl.i8 " & Clean_V & ", " & B_Off8);
            Pir_Emit.Emit_Inst (Ctx.E, New_B & " = or.i8 " & Cleared & ", " & Sh_V);
            Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & Bp & ", align 1");
         end;
      elsif Is_Bitfield then
         A95_CG_Expr.Composite.Emit_Store_Bitfield
           (Ctx        => Ctx,
            Base_Ptr   => Dst_Addr,
            Val_Reg    => Val_Reg,
            Val_Pir    => Dst_Pir,
            Span_Bytes => Span_Bytes,
            Bit_Off    => Bit_Off,
            Bit_Size   => Bit_Size);
      else
         Pir_Emit.Emit_Inst
           (Ctx.E, "store." & Dst_Pir & " " & Val_Reg
            & ", " & Dst_Addr & ", align " & Pir_Emit.Img (Natural'Max (1, Dst_Aln)));
      end if;
   end Emit_Store_Scalar_To_LValue;

   procedure Collect_Formals (Profile_Slice : List_Slice; Formals : out Formal_Vecs.Vector) is
   begin
      Formals.Clear;
      for I in 1 .. List_Length (Profile_Slice) loop
         declare
            PS  : constant Node_Id := List_Item (Profile_Slice, I);
            PSR : constant Node_Rec := Get_Node (PS);
            PT  : constant Node_Id := Resolve_Type_Mark (PSR.C1);
         begin
            for J in 1 .. List_Length (PSR.L1) loop
               Formals.Append
                 ((Def_Name   => List_Item (PSR.L1, J),
                   Param_Spec => PS,
                   Param_Type => PT,
                   Mode       => PSR.Mode_Kind,
                   Is_Access  => (PSR.Trait_Kind = An_Access_Definition_Trait),
                   Default_E  => PSR.C2,
                   Actual_E   => Nil_Node_Id));
            end loop;
         end;
      end loop;
   end Collect_Formals;

   procedure Bind_Actuals (Formals : in out Formal_Vecs.Vector; Actuals : List_Slice) is
      Pos_Idx : Positive := 1;
   begin
      for I in 1 .. List_Length (Actuals) loop
         declare
            Item : constant Node_Id := List_Item (Actuals, I);
            IR   : constant Node_Rec := Get_Node (Item);
            Fml  : Node_Id := Nil_Node_Id;
            Act  : Node_Id := Item;
         begin
            if IR.Elem_Kind = An_Association then
               Fml := IR.C1;
               Act := IR.C2;
            end if;

            if Node_Valid (Fml) then
               declare
                  FName : constant String := To_Lower (Name_Text (Get_Node (Fml).Name));
               begin
                  for K in 1 .. Natural (Formals.Length) loop
                     declare
                        FP : Formal_Param := Formals.Element (K);
                     begin
                        if Node_Valid (FP.Def_Name)
                          and then To_Lower (Name_Text (Get_Node (FP.Def_Name).Name)) = FName
                        then
                           FP.Actual_E := Act;
                           Formals.Replace_Element (K, FP);
                           exit;
                        end if;
                     end;
                  end loop;
               end;
            else
               if Pos_Idx <= Natural (Formals.Length) then
                  declare
                     FP : Formal_Param := Formals.Element (Pos_Idx);
                  begin
                     FP.Actual_E := Act;
                     Formals.Replace_Element (Pos_Idx, FP);
                     Pos_Idx := Pos_Idx + 1;
                  end;
               end if;
            end if;
         end;
      end loop;
   end Bind_Actuals;

   function Effective_Actual (FP : Formal_Param) return Node_Id is
   begin
      if Node_Valid (FP.Actual_E) then
         return FP.Actual_E;
      end if;
      return FP.Default_E;
   end Effective_Actual;

   function Formal_By_Name (Formals : Formal_Vecs.Vector; Name_Low : String) return Node_Id is
   begin
      for K in 1 .. Natural (Formals.Length) loop
         declare
            FP : constant Formal_Param := Formals.Element (K);
         begin
            if Node_Valid (FP.Def_Name)
              and then To_Lower (Name_Text (Get_Node (FP.Def_Name).Name)) = Name_Low
            then
               return Effective_Actual (FP);
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Formal_By_Name;

   function Explicit_Formal_By_Name (Formals : Formal_Vecs.Vector; Name_Low : String) return Node_Id is
   begin
      for K in 1 .. Natural (Formals.Length) loop
         declare
            FP : constant Formal_Param := Formals.Element (K);
         begin
            if Node_Valid (FP.Def_Name)
              and then To_Lower (Name_Text (Get_Node (FP.Def_Name).Name)) = Name_Low
            then
               return FP.Actual_E;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Explicit_Formal_By_Name;

   function Compute_Static_Link (Ctx : in out Context; Target_Subp : Node_Id) return String is
      Cur_Sub : Node_Id := Ctx.Cur_Subp_Node;
      Cur_Ptr : Unbounded_String;
   begin
      if not Node_Valid (Target_Subp) then
         return "null";
      end if;
      if Target_Subp = Cur_Sub and then Length (Ctx.Cur_Frame_Reg) > 0 then
         return To_String (Ctx.Cur_Frame_Reg);
      end if;
      Cur_Ptr := Ctx.Cur_SL_Reg;
      if Length (Cur_Ptr) = 0 then
         return "null";
      end if;
      if Node_Valid (Cur_Sub) and then Ctx.Subps.Contains (Cur_Sub) then
         Cur_Sub := Ctx.Subps.Element (Cur_Sub).Parent_Subp;
      end if;
      while Node_Valid (Cur_Sub) and then Cur_Sub /= Target_Subp loop
         exit when not Ctx.Subps.Contains (Cur_Sub);
         declare
            Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "sl");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = load.ptr " & To_String (Cur_Ptr) & ", align 8");
            Cur_Ptr := To_Unbounded_String (Nxt);
            Cur_Sub := Ctx.Subps.Element (Cur_Sub).Parent_Subp;
         end;
      end loop;
      return To_String (Cur_Ptr);
   end Compute_Static_Link;

   function Is_Protected_Op (Decl : Node_Id; Out_Prot_Type : out Node_Id) return Boolean is
      Cur : Node_Id := Decl;
   begin
      Out_Prot_Type := Nil_Node_Id;
      while Node_Valid (Cur) loop
         declare
            P : constant Node_Id := Get_Node (Cur).Parent;
         begin
            exit when not Node_Valid (P);
            declare
               PR : constant Node_Rec := Get_Node (P);
            begin
               if PR.Elem_Kind = A_Declaration then
                  if PR.Decl_Kind in A_Protected_Type_Declaration | A_Single_Protected_Declaration then
                     Out_Prot_Type := P;
                     return True;
                  elsif PR.Decl_Kind = A_Protected_Body_Declaration then
                     Out_Prot_Type := (if Node_Valid (PR.Sem_Decl) then PR.Sem_Decl else P);
                     return True;
                  elsif PR.Decl_Kind in A_Package_Declaration | A_Package_Body_Declaration
                                      | A_Procedure_Body_Declaration | A_Function_Body_Declaration
                  then
                     return False;
                  end if;
               end if;
            end;
            Cur := P;
         end;
      end loop;
      return False;
   end Is_Protected_Op;

   function Make_Str_Slice (Ctx : in out Context; Ptr_Reg, Len_I32 : String) return Expr_Val is
      Str_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.String_Decl else Nil_Node_Id);
      Len64 : constant String := Emit_Widen_To_I64 (Ctx, Len_I32, "i32", False);
      One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "s1");
      Res   : Expr_Val;
   begin
      Res.Kind           := EK_Slice;
      Res.Reg            := To_Unbounded_String (Ptr_Reg);
      Res.Ada_Type       := Str_T;
      Res.Pir_Type       := To_Unbounded_String ("ptr");
      Res.Align          := 1;
      Res.NDims          := 1;
      Res.First_Regs (1) := To_Unbounded_String (One64);
      Res.Last_Regs (1)  := To_Unbounded_String (Len64);
      return Res;
   end Make_Str_Slice;

   procedure Get_Str_Ptr_Len64
     (Ctx     : in out Context;
      SV      : Expr_Val;
      Ptr_Reg : out Unbounded_String;
      Len64   : out Unbounded_String)
   is
      F64 : Unbounded_String;
      L64 : Unbounded_String;
   begin
      Ptr_Reg := SV.Reg;
      A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
      Len64 := To_Unbounded_String (A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64)));
   end Get_Str_Ptr_Len64;

   function Has_Defaulted_Discriminants (T : Node_Id) return Boolean is
      Full_T : Node_Id;
   begin
      if not Node_Valid (T) or else Is_Class_Wide (T) then
         return False;
      end if;
      if not Is_Unconstrained (T) then
         return False;
      end if;
      Full_T := Full_Type_Decl (Base_Type_Decl (T));
      if not Node_Valid (Full_T) then
         return False;
      end if;
      declare
         TR : constant Node_Rec := Get_Node (Full_T);
      begin
         if Node_Valid (TR.C1)
           and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part
         then
            declare
               Discs : constant List_Slice := Get_Node (TR.C1).L1;
            begin
               if List_Length (Discs) > 0 then
                  return Node_Valid (Get_Node (List_Item (Discs, 1)).C2);
               end if;
            end;
         end if;
      end;
      return False;
   end Has_Defaulted_Discriminants;

   function Sanitize_Param_Ident (S : String) return String is
      Low : constant String := To_Lower (S);
      Hex : constant String := "0123456789ABCDEF";
      Res : Unbounded_String;
   begin
      for C of Low loop
         declare
            P : Natural := Character'Pos (C);
         begin
            if (C >= 'a' and then C <= 'z')
              or else (C >= '0' and then C <= '9')
              or else C = '_'
            then
               Append (Res, C);
            elsif C = '.' then
               Append (Res, "__");
            elsif P >= 128 then
               if (P >= 16#C0# and then P <= 16#D6#)
                 or else (P >= 16#D8# and then P <= 16#DE#)
               then
                  P := P + 32;
               end if;
               Append (Res, "_x");
               Append (Res, Hex (P / 16 + 1));
               Append (Res, Hex (P mod 16 + 1));
            else
               Append (Res, '_');
            end if;
         end;
      end loop;
      return To_String (Res);
   end Sanitize_Param_Ident;

   function Ensure_Enum_Image_Table
     (Ctx     : in out Context;
      Enum_T  : Node_Id;
      Out_Cnt : out Natural) return String
   is
      Full_T : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Enum_T));
      TDef   : constant Node_Id := (if Node_Valid (Full_T) then Get_Node (Full_T).C2 else Nil_Node_Id);
      Sym    : constant String := "@__ada_etbl_" & Strip_At (Mangle_Name (Ctx, Full_T, "e"));
      Buf    : Unbounded_String;
   begin
      Out_Cnt := 0;
      if not Node_Valid (TDef)
        or else Get_Node (TDef).Type_Kind /= An_Enumeration_Type_Definition
      then
         if Ctx.Sem /= null and then Full_T = Ctx.Sem.Std.Boolean_Decl then
            Out_Cnt := 2;
            declare
               S0 : constant String := Intern_C_String (Ctx, "FALSE");
               S1 : constant String := Intern_C_String (Ctx, "TRUE");
            begin
               Pir_Emit.Add_Data_Decl
                 (Ctx.E, "@__ada_etbl_boolean",
                  "@__ada_etbl_boolean = data align 8 { ptr " & S0 & ", ptr " & S1 & " }");
               return "@__ada_etbl_boolean";
            end;
         end if;
         return "";
      end if;

      declare
         Lits : constant List_Slice := Get_Node (TDef).L1;
      begin
         Out_Cnt := List_Length (Lits);
         if Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            return Sym;
         end if;
         Buf := To_Unbounded_String (Sym & " = data align 8 { ");
         for I in 1 .. Out_Cnt loop
            if I > 1 then
               Append (Buf, ", ");
            end if;
            declare
               Lit : constant Node_Id := List_Item (Lits, I);
               DN  : constant Node_Id := First_Def_Name (Lit);
               Raw : constant String := (if Node_Valid (DN) then Name_Text (Get_Node (DN).Name) else "LIT");
               Img : constant String :=
                 (if Raw'Length >= 2 and then Raw (Raw'First) = '''
                  then Raw
                  else To_Upper (Raw));
               CS  : constant String := Intern_C_String (Ctx, Img);
            begin
               Append (Buf, "ptr " & CS);
            end;
         end loop;
         if Out_Cnt = 0 then
            Append (Buf, "ptr null");
         end if;
         Append (Buf, " }");
         Pir_Emit.Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
         return Sym;
      end;
   end Ensure_Enum_Image_Table;

   function Emit_Str_Index
     (Ctx         : in out Context;
      Src_Ptr     : String;
      Src_First64 : String;
      Src_Len64   : String;
      Pat_Ptr     : String;
      Pat_Len64   : String;
      Going_I32   : String) return String
   is
      EmptyP : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixep");
      Lim    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixlim");
      Is_Bk  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixbk");
      StartI : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixst");
      StepI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixdp");
      Neg1   : constant String := Emit_Int_Const (Ctx, -1, "i64", "ixm1");
      Pos1   : constant String := Emit_Int_Const (Ctx, 1, "i64", "ixp1");
      Zero64 : constant String := Emit_Int_Const (Ctx, 0, "i64", "ixz");
      Outer  : constant String := Pir_Emit.Next_Label (Ctx.E, "ix_o");
      Inner  : constant String := Pir_Emit.Next_Label (Ctx.E, "ix_i");
      Cmp_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "ix_c");
      Found  : constant String := Pir_Emit.Next_Label (Ctx.E, "ix_f");
      NextO  : constant String := Pir_Emit.Next_Label (Ctx.E, "ix_n");
      Done   : constant String := Pir_Emit.Next_Label (Ctx.E, "ix_d");
      I_R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixi");
      J_R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixj");
      Res_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixr");
      C_Lo   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixlo");
      C_Hi   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixhi");
      C_O    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixco");
      C_I    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixci");
      IJ     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixij");
      SP_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixsp");
      PP_J   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixpp");
      B1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixb1");
      B2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixb2");
      Eq     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixeq");
      JN     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixjn");
      IN_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixin");
      Pos    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ixpos");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, EmptyP & " = cmp_le_s.i64 " & Pat_Len64 & ", 0");
      Emit_Check_Fail_If (Ctx, EmptyP, "@__ada_exc_pattern_error");
      Pir_Emit.Emit_Inst (Ctx.E, Lim    & " = sub.i64 " & Src_Len64 & ", " & Pat_Len64);
      Pir_Emit.Emit_Inst (Ctx.E, Is_Bk  & " = cmp_ne.i32 " & Going_I32 & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, StartI & " = select.i64 " & Is_Bk & ", " & Lim & ", " & Zero64);
      Pir_Emit.Emit_Inst (Ctx.E, StepI  & " = select.i64 " & Is_Bk & ", " & Neg1 & ", " & Pos1);
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Outer & "(" & StartI & ")");
      Pir_Emit.Emit_Label (Ctx.E, Outer, I_R & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C_Lo & " = cmp_ge_s.i64 " & I_R & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, C_Hi & " = cmp_le_s.i64 " & I_R & ", " & Lim);
      Pir_Emit.Emit_Inst (Ctx.E, C_O  & " = and.i8 " & C_Lo & ", " & C_Hi);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C_O & ", " & Inner & "(0), " & Done & "(0)");
      Pir_Emit.Emit_Label (Ctx.E, Inner, J_R & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C_I & " = cmp_lt_s.i64 " & J_R & ", " & Pat_Len64);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C_I & ", " & Cmp_L & ", " & Found);
      Pir_Emit.Emit_Label (Ctx.E, Cmp_L);
      Pir_Emit.Emit_Inst (Ctx.E, IJ   & " = add.i64 " & I_R & ", " & J_R);
      Pir_Emit.Emit_Inst (Ctx.E, SP_I & " = ptr_add.i64 " & Src_Ptr & ", " & IJ);
      Pir_Emit.Emit_Inst (Ctx.E, PP_J & " = ptr_add.i64 " & Pat_Ptr & ", " & J_R);
      Pir_Emit.Emit_Inst (Ctx.E, B1   & " = load.i8 " & SP_I & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, B2   & " = load.i8 " & PP_J & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, Eq   & " = cmp_eq.i8 " & B1 & ", " & B2);
      Pir_Emit.Emit_Inst (Ctx.E, JN   & " = add.i64 " & J_R & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Eq & ", " & Inner & "(" & JN & "), " & NextO);
      Pir_Emit.Emit_Label (Ctx.E, NextO);
      Pir_Emit.Emit_Inst (Ctx.E, IN_R & " = add.i64 " & I_R & ", " & StepI);
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Outer & "(" & IN_R & ")");
      Pir_Emit.Emit_Label (Ctx.E, Found);
      Pir_Emit.Emit_Inst (Ctx.E, Pos & " = add.i64 " & Src_First64 & ", " & I_R);
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & Pos & ")");
      Pir_Emit.Emit_Label (Ctx.E, Done, Res_R & ": i64");
      return Emit_Int_Convert (Ctx, Res_R, "i64", "i32", False);
   end Emit_Str_Index;

   function Emit_Str_Count
     (Ctx       : in out Context;
      Src_Ptr   : String;
      Src_Len64 : String;
      Pat_Ptr   : String;
      Pat_Len64 : String) return String
   is
      EmptyP : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctep");
      Lim    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctlim");
      Outer  : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_o");
      Inner  : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_i");
      Cmp_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_c");
      Match  : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_m");
      NextO  : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_n");
      Done   : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_d");
      I_R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cti");
      Cnt_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctc");
      J_R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctj");
      Res_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctr");
      C_O    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctco");
      C_I    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctci");
      IJ     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctij");
      SP_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctsp");
      PP_J   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctpp");
      B1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctb1");
      B2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctb2");
      Eq     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cteq");
      JN     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctjn");
      IN1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctin1");
      IN2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctin2");
      CN     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctcn");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, EmptyP & " = cmp_le_s.i64 " & Pat_Len64 & ", 0");
      Emit_Check_Fail_If (Ctx, EmptyP, "@__ada_exc_pattern_error");
      Pir_Emit.Emit_Inst (Ctx.E, Lim & " = sub.i64 " & Src_Len64 & ", " & Pat_Len64);
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Outer & "(0, 0)");
      Pir_Emit.Emit_Label (Ctx.E, Outer, I_R & ": i64, " & Cnt_R & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C_O & " = cmp_le_s.i64 " & I_R & ", " & Lim);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C_O & ", " & Inner & "(0), " & Done & "(" & Cnt_R & ")");
      Pir_Emit.Emit_Label (Ctx.E, Inner, J_R & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C_I & " = cmp_lt_s.i64 " & J_R & ", " & Pat_Len64);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C_I & ", " & Cmp_L & ", " & Match);
      Pir_Emit.Emit_Label (Ctx.E, Cmp_L);
      Pir_Emit.Emit_Inst (Ctx.E, IJ   & " = add.i64 " & I_R & ", " & J_R);
      Pir_Emit.Emit_Inst (Ctx.E, SP_I & " = ptr_add.i64 " & Src_Ptr & ", " & IJ);
      Pir_Emit.Emit_Inst (Ctx.E, PP_J & " = ptr_add.i64 " & Pat_Ptr & ", " & J_R);
      Pir_Emit.Emit_Inst (Ctx.E, B1   & " = load.i8 " & SP_I & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, B2   & " = load.i8 " & PP_J & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, Eq   & " = cmp_eq.i8 " & B1 & ", " & B2);
      Pir_Emit.Emit_Inst (Ctx.E, JN   & " = add.i64 " & J_R & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Eq & ", " & Inner & "(" & JN & "), " & NextO);
      Pir_Emit.Emit_Label (Ctx.E, NextO);
      Pir_Emit.Emit_Inst (Ctx.E, IN1 & " = add.i64 " & I_R & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Outer & "(" & IN1 & ", " & Cnt_R & ")");
      Pir_Emit.Emit_Label (Ctx.E, Match);
      Pir_Emit.Emit_Inst (Ctx.E, IN2 & " = add.i64 " & I_R & ", " & Pat_Len64);
      Pir_Emit.Emit_Inst (Ctx.E, CN  & " = add.i64 " & Cnt_R & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Outer & "(" & IN2 & ", " & CN & ")");
      Pir_Emit.Emit_Label (Ctx.E, Done, Res_R & ": i64");
      return Emit_Int_Convert (Ctx, Res_R, "i64", "i32", False);
   end Emit_Str_Count;

   function Emit_Str_Compare
     (Ctx    : in out Context;
      LP     : String;
      LL64   : String;
      RP     : String;
      RL64   : String;
      Op_Low : String) return String
   is
      MinL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "scmin");
      LoopL : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_lp");
      Bd    : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_bd");
      DiffL : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_df");
      EndL  : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_en");
      Done  : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_dn");
      Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sci");
      Cnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "scc");
      P1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scp1");
      P2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scp2");
      B1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scb1");
      B2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scb2");
      Ne    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scne");
      Nxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "scn");
      D1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scd1");
      D2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scd2");
      DR    : constant String := Pir_Emit.Next_Reg (Ctx.E, "scdr");
      LR    : constant String := Pir_Emit.Next_Reg (Ctx.E, "sclr");
      Res_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "scr");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, MinL & " = min_s.i64 " & LL64 & ", " & RL64);
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & LoopL & "(0)");
      Pir_Emit.Emit_Label (Ctx.E, LoopL, Idx & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & MinL);
      Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & EndL);
      Pir_Emit.Emit_Label (Ctx.E, Bd);
      Pir_Emit.Emit_Inst (Ctx.E, P1  & " = ptr_add.i64 " & LP & ", " & Idx);
      Pir_Emit.Emit_Inst (Ctx.E, P2  & " = ptr_add.i64 " & RP & ", " & Idx);
      Pir_Emit.Emit_Inst (Ctx.E, B1  & " = load.i8 " & P1 & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, B2  & " = load.i8 " & P2 & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, Ne  & " = cmp_ne.i8 " & B1 & ", " & B2);
      Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Ne & ", " & DiffL & "(" & B1 & ", " & B2 & "), " & LoopL & "(" & Nxt & ")");
      Pir_Emit.Emit_Label (Ctx.E, DiffL, D1 & ": i8, " & D2 & ": i8");
      if Op_Low = """=""" then
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(0)");
      elsif Op_Low = """<""" or else Op_Low = """<=""" then
         Pir_Emit.Emit_Inst (Ctx.E, DR & " = cmp_lt_u.i8 " & D1 & ", " & D2);
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & DR & ")");
      else
         Pir_Emit.Emit_Inst (Ctx.E, DR & " = cmp_gt_u.i8 " & D1 & ", " & D2);
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & DR & ")");
      end if;
      Pir_Emit.Emit_Label (Ctx.E, EndL);
      declare
         LCmp : constant String :=
           (if Op_Low = """=""" then "cmp_eq.i64"
            elsif Op_Low = """<""" then "cmp_lt_s.i64"
            elsif Op_Low = """<=""" then "cmp_le_s.i64"
            elsif Op_Low = """>""" then "cmp_gt_s.i64"
            else "cmp_ge_s.i64");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, LR & " = " & LCmp & " " & LL64 & ", " & RL64);
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & LR & ")");
      end;
      Pir_Emit.Emit_Label (Ctx.E, Done, Res_R & ": i8");
      return Res_R;
   end Emit_Str_Compare;

   procedure Emit_Str_Trim
     (Ctx     : in out Context;
      SP      : String;
      SL64    : String;
      Side32  : String;
      Out_Ptr : out Unbounded_String;
      Out_L64 : out Unbounded_String)
   is
      -- Side: 0=Left, 1=Right, 2=Both
      L_Lp : constant String := Pir_Emit.Next_Label (Ctx.E, "tl_lp");
      L_Ch : constant String := Pir_Emit.Next_Label (Ctx.E, "tl_ch");
      L_Dn : constant String := Pir_Emit.Next_Label (Ctx.E, "tl_dn");
      R_Lp : constant String := Pir_Emit.Next_Label (Ctx.E, "tr_lp");
      R_Ch : constant String := Pir_Emit.Next_Label (Ctx.E, "tr_ch");
      R_Dn : constant String := Pir_Emit.Next_Label (Ctx.E, "tr_dn");
      Do_L : constant String := Pir_Emit.Next_Reg (Ctx.E, "dl");
      Do_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "dr");
      I_L  : constant String := Pir_Emit.Next_Reg (Ctx.E, "il");
      I_L2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "il2");
      I_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ir");
      I_R2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ir2");
      C1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc1");
      C2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc2");
      P1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tp1");
      B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tb1");
      Sp1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ts1");
      NL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tnl");
      C3   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc3");
      C4   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc4");
      RM1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "trm");
      P2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tp2");
      B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tb2");
      Sp2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ts2");
      OutP : constant String := Pir_Emit.Next_Reg (Ctx.E, "top");
      OutL : constant String := Pir_Emit.Next_Reg (Ctx.E, "tol");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, Do_L & " = cmp_ne.i32 " & Side32 & ", 1");
      Pir_Emit.Emit_Inst (Ctx.E, Do_R & " = cmp_ne.i32 " & Side32 & ", 0");
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Lp & "(0)");
      Pir_Emit.Emit_Label (Ctx.E, L_Lp, I_L & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & I_L & ", " & SL64);
      Pir_Emit.Emit_Inst (Ctx.E, C2 & " = and.i8 " & Do_L & ", " & C1);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C2 & ", " & L_Ch & ", " & L_Dn & "(" & I_L & ")");
      Pir_Emit.Emit_Label (Ctx.E, L_Ch);
      Pir_Emit.Emit_Inst (Ctx.E, P1  & " = ptr_add.i64 " & SP & ", " & I_L);
      Pir_Emit.Emit_Inst (Ctx.E, B1  & " = load.i8 " & P1 & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, Sp1 & " = cmp_eq.i8 " & B1 & ", 32");
      Pir_Emit.Emit_Inst (Ctx.E, NL  & " = add.i64 " & I_L & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Sp1 & ", " & L_Lp & "(" & NL & "), " & L_Dn & "(" & I_L & ")");
      Pir_Emit.Emit_Label (Ctx.E, L_Dn, I_L2 & ": i64");
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & R_Lp & "(" & SL64 & ")");
      Pir_Emit.Emit_Label (Ctx.E, R_Lp, I_R & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C3 & " = cmp_gt_s.i64 " & I_R & ", " & I_L2);
      Pir_Emit.Emit_Inst (Ctx.E, C4 & " = and.i8 " & Do_R & ", " & C3);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C4 & ", " & R_Ch & ", " & R_Dn & "(" & I_R & ")");
      Pir_Emit.Emit_Label (Ctx.E, R_Ch);
      Pir_Emit.Emit_Inst (Ctx.E, RM1 & " = sub.i64 " & I_R & ", 1");
      Pir_Emit.Emit_Inst (Ctx.E, P2  & " = ptr_add.i64 " & SP & ", " & RM1);
      Pir_Emit.Emit_Inst (Ctx.E, B2  & " = load.i8 " & P2 & ", align 1");
      Pir_Emit.Emit_Inst (Ctx.E, Sp2 & " = cmp_eq.i8 " & B2 & ", 32");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Sp2 & ", " & R_Lp & "(" & RM1 & "), " & R_Dn & "(" & I_R & ")");
      Pir_Emit.Emit_Label (Ctx.E, R_Dn, I_R2 & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, OutP & " = ptr_add.i64 " & SP & ", " & I_L2);
      Pir_Emit.Emit_Inst (Ctx.E, OutL & " = sub.i64 " & I_R2 & ", " & I_L2);
      Out_Ptr := To_Unbounded_String (OutP);
      Out_L64 := To_Unbounded_String (OutL);
   end Emit_Str_Trim;

   function Ensure_Latin1_To_Basic_Table (Ctx : in out Context) return String is
      Sym : constant String := "@__ada_latin1_to_basic";
      Buf : Unbounded_String;
      V   : Natural;
   begin
      if Pir_Emit.Has_Symbol (Ctx.E, Sym) then
         return Sym;
      end if;
      Buf := To_Unbounded_String (Sym & " = data align 1 { ");
      for C in 0 .. 255 loop
         if C > 0 then
            Append (Buf, ", ");
         end if;
         case C is
            when 192 .. 197 => V := 65;   -- A
            when 199        => V := 67;   -- C
            when 200 .. 203 => V := 69;   -- E
            when 204 .. 207 => V := 73;   -- I
            when 209        => V := 78;   -- N
            when 210 .. 214 => V := 79;   -- O
            when 216        => V := 79;   -- O (Ø)
            when 217 .. 220 => V := 85;   -- U
            when 221        => V := 89;   -- Y
            when 224 .. 229 => V := 97;   -- a
            when 231        => V := 99;   -- c
            when 232 .. 235 => V := 101;  -- e
            when 236 .. 239 => V := 105;  -- i
            when 241        => V := 110;  -- n
            when 242 .. 246 => V := 111;  -- o
            when 248        => V := 111;  -- o (ø)
            when 249 .. 252 => V := 117;  -- u
            when 253 | 255  => V := 121;  -- y
            when others     => V := C;
         end case;
         Append (Buf, "i8 " & Pir_Emit.Img (V));
      end loop;
      Append (Buf, " }");
      Pir_Emit.Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
      return Sym;
   end Ensure_Latin1_To_Basic_Table;

   -- =========================================================================
   -- Predefined RTL Unit / Subprogram Identification
   -- =========================================================================

   function Original_Unit_And_Pkg_Path (Decl : Node_Id; Out_Subp_Name : out Unbounded_String) return String is
      Orig  : Node_Id := Decl;
      Chain : Node_Vecs.Vector;
      Cur   : Node_Id;
      U     : Unit_Id;
      Res   : Unbounded_String;
   begin
      Out_Subp_Name := Null_Unbounded_String;
      if not Node_Valid (Orig) then
         return "";
      end if;

      -- Unwrap subprogram renamings / generic formal aliases and generic subprogram instantiations
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Orig);
         declare
            ORec : constant Node_Rec := Get_Node (Orig);
         begin
            if ORec.Elem_Kind = A_Declaration
              and then ORec.Decl_Kind in A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration
            then
               if Node_Valid (ORec.Sem_Decl) and then ORec.Sem_Decl /= Orig then
                  Orig := ORec.Sem_Decl;
               elsif Node_Valid (ORec.Sem_Extra) and then ORec.Sem_Extra /= Orig then
                  Orig := ORec.Sem_Extra;
               elsif Node_Valid (ORec.C2) then
                  declare
                     Ren : constant Node_Id := ORec.C2;
                     RR  : constant Node_Rec := Get_Node (Ren);
                  begin
                     if Node_Valid (RR.Sem_Def) then
                        Orig := Decl_Of_Def_Name (RR.Sem_Def);
                     elsif Node_Valid (RR.Sem_Decl) and then RR.Sem_Decl /= Orig then
                        Orig := RR.Sem_Decl;
                     elsif RR.Elem_Kind = An_Expression and then RR.Expr_Kind = A_Selected_Component
                       and then Node_Valid (RR.C2)
                     then
                        if Node_Valid (Get_Node (RR.C2).Sem_Def) then
                           Orig := Decl_Of_Def_Name (Get_Node (RR.C2).Sem_Def);
                        elsif Node_Valid (Get_Node (RR.C2).Sem_Decl) then
                           Orig := Get_Node (RR.C2).Sem_Decl;
                        else
                           exit;
                        end if;
                     else
                        exit;
                     end if;
                  end;
               else
                  exit;
               end if;
            elsif ORec.Elem_Kind = A_Declaration
              and then ORec.Decl_Kind in A_Procedure_Instantiation | A_Function_Instantiation
            then
               if Node_Valid (ORec.Sem_Extra) and then ORec.Sem_Extra /= Orig then
                  Orig := ORec.Sem_Extra;
               elsif Node_Valid (ORec.C1)
                 and then Node_Valid (Get_Node (ORec.C1).Sem_Decl)
                 and then Get_Node (ORec.C1).Sem_Decl /= Orig
               then
                  Orig := Get_Node (ORec.C1).Sem_Decl;
               else
                  exit;
               end if;
            else
               exit;
            end if;
         end;
      end loop;

      if not Node_Valid (Orig) then
         return "";
      end if;

      -- Follow generic instantiation origin if this subprogram is inside a generic instance
      if Node_Valid (Get_Node (Orig).Sem_Inst_From) then
         Orig := Get_Node (Orig).Sem_Inst_From;
      end if;

      declare
         DN : constant Node_Id := First_Def_Name (Orig);
      begin
         if Node_Valid (DN) then
            Out_Subp_Name := To_Unbounded_String (To_Lower (Name_Text (Get_Node (DN).Name)));
         end if;
      end;

      U := Get_Node (Orig).Unit;
      Cur := Get_Node (Orig).Parent;
      while Node_Valid (Cur) loop
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind = A_Declaration
              and then CR.Decl_Kind in A_Package_Declaration | A_Generic_Package_Declaration
                                     | A_Package_Body_Declaration | A_Package_Instantiation
            then
               -- If enclosing package was instantiated from a predefined generic, jump to its origin!
               if Node_Valid (CR.Sem_Inst_From) then
                  Cur := CR.Sem_Inst_From;
                  U   := Get_Node (Cur).Unit;
               end if;
               Chain.Append (Cur);
            end if;
            Cur := Get_Node (Cur).Parent;
         end;
      end loop;

      if Unit_Valid (U) then
         declare
            UR : constant Unit_Rec := Get_Unit (U);
            FN : constant String := To_Lower (To_String (UR.Full_Name));
         begin
            Res := To_Unbounded_String (FN);
            -- Append nested package names (e.g. "integer_io" inside "ada.text_io")
            if Chain.Length >= 2 then
               for I in reverse 1 .. Natural (Chain.Length) - 1 loop
                  declare
                     DN : constant Node_Id := First_Def_Name (Chain.Element (I));
                  begin
                     if Node_Valid (DN) then
                        Append (Res, "." & To_Lower (Name_Text (Get_Node (DN).Name)));
                     end if;
                  end;
               end loop;
            end if;
         end;
      end if;

      return To_String (Res);
   end Original_Unit_And_Pkg_Path;

   -- =========================================================================
   -- Predefined RTL Direct Code Generation
   -- =========================================================================

   function Try_Emit_Predefined_RTL_Call
     (Ctx       : in out Context;
      Call_Node : Node_Id;
      Subp_Decl : Node_Id;
      Actuals   : List_Slice;
      Is_Func   : Boolean;
      Handled   : out Boolean) return Expr_Val
   is
      Subp_Low_U : Unbounded_String;
      Pkg_Path   : constant String := Original_Unit_And_Pkg_Path (Subp_Decl, Subp_Low_U);
      Subp_Low   : constant String := To_String (Subp_Low_U);
      Eff_Decl   : constant Node_Id :=
        (if Get_Node (Subp_Decl).Elem_Kind = A_Declaration
            and then Get_Node (Subp_Decl).Decl_Kind in A_Procedure_Instantiation | A_Function_Instantiation
         then (if Node_Valid (Get_Node (Subp_Decl).Sem_Extra) then Get_Node (Subp_Decl).Sem_Extra
               elsif Node_Valid (Get_Node (Subp_Decl).C1)
                 and then Node_Valid (Get_Node (Get_Node (Subp_Decl).C1).Sem_Decl)
               then Get_Node (Get_Node (Subp_Decl).C1).Sem_Decl
               else Subp_Decl)
         else Subp_Decl);
      DR         : constant Node_Rec := Get_Node (Eff_Decl);
      Formals    : Formal_Vecs.Vector;
      Bool_T     : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
      Int_T      : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Integer_Decl else Nil_Node_Id);
      Char_T     : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Character_Decl else Nil_Node_Id);
      Ret_T      : constant Node_Id :=
        (if Is_Func and then Node_Valid (Get_Node (Call_Node).Sem_Type) then Get_Node (Call_Node).Sem_Type
         elsif Is_Func and then Node_Valid (DR.C1) then Resolve_Type_Mark (DR.C1)
         else Nil_Node_Id);
      Res        : Expr_Val;

      function Eval_File_Or_Default (Is_Input : Boolean) return String is
         FE : constant Node_Id := Formal_By_Name (Formals, "file");
         R  : Unbounded_String;
      begin
         if Node_Valid (FE) then
            declare
               FV : constant Expr_Val := Emit_Expr (Ctx, FE);
            begin
               return Emit_Widen_To_I64 (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), False);
            end;
         elsif Is_Input then
            Emit_Call_Or_Invoke (Ctx, "@__ada_tio_cur_in", "", "i64", R, Nounwind => True);
            return To_String (R);
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_tio_cur_out", "", "i64", R, Nounwind => True);
            return To_String (R);
         end if;
      end Eval_File_Or_Default;

      function Get_Generic_Actual_Type (Decl : Node_Id; Param_Idx : Positive) return Node_Id is
         Cur : Node_Id := Decl;
      begin
         while Node_Valid (Cur) loop
            if Ctx.Sem /= null and then Has_Sem (Cur) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Cur);
               begin
                  if not SI.Inst_Actuals.Is_Empty then
                     declare
                        Count : Natural := 0;
                        Orig  : constant Node_Id :=
                          (if Node_Valid (Get_Node (Cur).Sem_Inst_From) then Get_Node (Cur).Sem_Inst_From
                           elsif Node_Valid (Get_Node (Cur).C1)
                             and then Node_Valid (Get_Node (Get_Node (Cur).C1).Sem_Decl)
                           then Get_Node (Get_Node (Cur).C1).Sem_Decl
                           else Nil_Node_Id);
                     begin
                        if Node_Valid (Orig) then
                           declare
                              GFormals : constant List_Slice := Get_Node (Orig).L5;
                           begin
                              for K in 1 .. List_Length (GFormals) loop
                                 declare
                                    GF : constant Node_Id := List_Item (GFormals, K);
                                 begin
                                    Count := Count + 1;
                                    if Count = Param_Idx and then SI.Inst_Actuals.Contains (GF) then
                                       return SI.Inst_Actuals.Element (GF);
                                    end if;
                                 end;
                              end loop;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
            Cur := Get_Node (Cur).Parent;
         end loop;
         return Nil_Node_Id;
      end Get_Generic_Actual_Type;

   begin
      Handled := False;
      if Pkg_Path'Length = 0 then
         return Res;
      end if;

      Collect_Formals (DR.L2, Formals);
      Bind_Actuals (Formals, Actuals);

      -- =====================================================================
      -- 1. Ada.Unchecked_Conversion
      -- =====================================================================
      if Pkg_Path = "ada.unchecked_conversion" or else Pkg_Path = "unchecked_conversion" then
         Handled := True;
         declare
            Src_E : constant Node_Id := (if Natural (Formals.Length) >= 1 then Effective_Actual (Formals.Element (1)) else Nil_Node_Id);
            SV    : constant Expr_Val := Emit_Expr (Ctx, Src_E);
            STI   : constant Type_Info := Get_Type_Info (Ctx, SV.Ada_Type);
            DTI   : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
         begin
            -- Fast path: equal-width scalar bitcast
            if SV.Kind = EK_Scalar and then DTI.Kind = TK_Scalar
              and then STI.Byte_Size = DTI.Byte_Size
              and then To_String (SV.Pir_Type) /= "ptr"
              and then To_String (DTI.Pir_Type) /= "ptr"
            then
               if To_String (SV.Pir_Type) = To_String (DTI.Pir_Type) then
                  Res := SV;
                  Res.Ada_Type := Ret_T;
                  return Res;
               else
                  declare
                     BC : constant String := Pir_Emit.Next_Reg (Ctx.E, "uc");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, BC & " = bitcast." & To_String (DTI.Pir_Type) & " " & To_String (SV.Reg));
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (BC);
                     Res.Ada_Type := Ret_T;
                     Res.Pir_Type := DTI.Pir_Type;
                     Res.Align    := DTI.Align;
                     return Res;
                  end;
               end if;
            elsif SV.Kind = EK_Scalar and then DTI.Kind = TK_Scalar
              and then (To_String (SV.Pir_Type) = "ptr" or else To_String (DTI.Pir_Type) = "ptr")
              and then To_String (SV.Pir_Type) /= "f32" and then To_String (SV.Pir_Type) /= "f64"
              and then To_String (DTI.Pir_Type) /= "f32" and then To_String (DTI.Pir_Type) /= "f64"
            then
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), To_String (DTI.Pir_Type), True));
               Res.Ada_Type := Ret_T;
               Res.Pir_Type := DTI.Pir_Type;
               Res.Align    := DTI.Align;
               return Res;
            elsif SV.Kind = EK_Scalar and then DTI.Kind = TK_Scalar
              and then ((To_String (SV.Pir_Type) = "ptr" and then To_String (DTI.Pir_Type) = "f64")
                        or else (To_String (SV.Pir_Type) = "f64" and then To_String (DTI.Pir_Type) = "ptr"))
            then
               declare
                  Tmp64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucp");
                  Out_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucf");
               begin
                  if To_String (SV.Pir_Type) = "ptr" then
                     Pir_Emit.Emit_Inst (Ctx.E, Tmp64 & " = ptrtoint.i64 " & To_String (SV.Reg));
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = bitcast.f64 " & Tmp64);
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, Tmp64 & " = bitcast.i64 " & To_String (SV.Reg));
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = inttoptr.ptr " & Tmp64);
                  end if;
                  Res.Kind     := EK_Scalar;
                  Res.Reg      := To_Unbounded_String (Out_R);
                  Res.Ada_Type := Ret_T;
                  Res.Pir_Type := DTI.Pir_Type;
                  Res.Align    := DTI.Align;
                  return Res;
               end;
            else
               -- General memory-based bit-reinterpretation
               declare
                  SSz  : constant Natural := Natural'Max (1, Elem_Storage_Size (STI));
                  DSz  : constant Natural := Natural'Max (1, Elem_Storage_Size (DTI));
                  CSz  : constant Natural := Natural'Min (SSz, DSz);
                  Aln  : constant Natural := Natural'Max (Elem_Storage_Align (STI), Elem_Storage_Align (DTI));
                  Dst  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucd");
                  SrcP : Unbounded_String;
               begin
                  Pir_Emit.Emit_Entry_Alloca
                    (Ctx.E, Dst & " = alloca.ptr " & Pir_Emit.Img (DSz) & ", align " & Pir_Emit.Img (Aln));
                  Pir_Emit.Emit_Inst (Ctx.E, "memset " & Dst & ", 0, " & Pir_Emit.Img (DSz) & ", align " & Pir_Emit.Img (Aln));
                  if SV.Kind = EK_Scalar then
                     declare
                        SB : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucs");
                     begin
                        Pir_Emit.Emit_Entry_Alloca
                          (Ctx.E, SB & " = alloca " & To_String (SV.Pir_Type) & ", align " & Pir_Emit.Img (Natural'Max (1, SV.Align)));
                        Pir_Emit.Emit_Inst
                          (Ctx.E, "store." & To_String (SV.Pir_Type) & " " & To_String (SV.Reg)
                           & ", " & SB & ", align " & Pir_Emit.Img (Natural'Max (1, SV.Align)));
                        SrcP := To_Unbounded_String (SB);
                     end;
                  else
                     SrcP := SV.Reg;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (SrcP) & ", " & Pir_Emit.Img (CSz) & ", align 1");
                  if DTI.Kind = TK_Scalar then
                     declare
                        LV : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucv");
                     begin
                        Pir_Emit.Emit_Inst
                          (Ctx.E, LV & " = load." & To_String (DTI.Pir_Type) & " " & Dst & ", align " & Pir_Emit.Img (DTI.Align));
                        Res.Kind     := EK_Scalar;
                        Res.Reg      := To_Unbounded_String (LV);
                        Res.Ada_Type := Ret_T;
                        Res.Pir_Type := DTI.Pir_Type;
                        Res.Align    := DTI.Align;
                        return Res;
                     end;
                  else
                     Res.Kind     := (if DTI.Kind = TK_Fat_Subp then EK_Fat_Subp else EK_Addr);
                     Res.Reg      := To_Unbounded_String (Dst);
                     Res.Ada_Type := Ret_T;
                     Res.Pir_Type := DTI.Pir_Type;
                     Res.Align    := Elem_Storage_Align (DTI);
                     return Res;
                  end if;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 2. Ada.Unchecked_Deallocation
      -- =====================================================================
      if Pkg_Path = "ada.unchecked_deallocation" or else Pkg_Path = "unchecked_deallocation" then
         Handled := True;
         declare
            XE    : constant Node_Id := (if Natural (Formals.Length) >= 1 then Effective_Actual (Formals.Element (1)) else Nil_Node_Id);
            LV    : constant Expr_Val := Emit_LValue (Ctx, XE);
            Des_T : constant Node_Id := Designated_Type (LV.Ada_Type);
            Ptr_V : constant String := Pir_Emit.Next_Reg (Ctx.E, "fp");
            NZ    : constant String := Pir_Emit.Next_Reg (Ctx.E, "nz");
            Do_F  : constant String := Pir_Emit.Next_Label (Ctx.E, "dofree");
            Done  : constant String := Pir_Emit.Next_Label (Ctx.E, "freedone");
            Dummy : Unbounded_String;
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Ptr_V & " = load.ptr " & To_String (LV.Reg) & ", align 8");
            Pir_Emit.Emit_Inst (Ctx.E, NZ & " = cmp_ne.ptr " & Ptr_V & ", null");
            Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Do_F & ", " & Done);
            Pir_Emit.Emit_Label (Ctx.E, Do_F);
            if Node_Valid (Des_T) then
               Emit_Call_Or_Invoke (Ctx, "@__ada_fin_unregister", Ptr_V, "void", Dummy, Nounwind => True);
               A95_CG_Expr.Composite.Emit_Deep_Finalize (Ctx, Ptr_V, Des_T);
            end if;
            Emit_Call_Or_Invoke (Ctx, "@__ada_free", Ptr_V, "void", Dummy, Nounwind => True);
            Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, " & To_String (LV.Reg) & ", align 8");
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done);
            Pir_Emit.Emit_Label (Ctx.E, Done);
            return Res;
         end;
      end if;

      -- =====================================================================
      -- 3. System, System.Storage_Elements, System.Address_To_Access_Conversions
      -- =====================================================================
      if Pkg_Path = "system"
        and then (Subp_Low = """=""" or else Subp_Low = """/="""
                  or else Subp_Low = """<""" or else Subp_Low = """<="""
                  or else Subp_Low = """>""" or else Subp_Low = """>=""")
      then
         Handled := True;
         declare
            LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
            RV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
            L64 : constant String := Emit_Int_Convert (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), "i64", True);
            R64 : constant String := Emit_Int_Convert (Ctx, To_String (RV.Reg), To_String (RV.Pir_Type), "i64", True);
            Cmp : constant String :=
              (if Subp_Low = """=""" then "cmp_eq.i64"
               elsif Subp_Low = """/=""" then "cmp_ne.i64"
               elsif Subp_Low = """<""" then "cmp_lt_u.i64"
               elsif Subp_Low = """<=""" then "cmp_le_u.i64"
               elsif Subp_Low = """>""" then "cmp_gt_u.i64"
               else "cmp_ge_u.i64");
            Out_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "sa");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = " & Cmp & " " & L64 & ", " & R64);
            Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
            Res.Reg := To_Unbounded_String (Out_R);
            return Res;
         end;
      end if;

      if Pkg_Path = "system.storage_elements" then
         if Subp_Low = """+""" or else Subp_Low = """-""" or else Subp_Low = """mod""" then
            Handled := True;
            declare
               LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               RV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
               L64 : constant String := Emit_Int_Convert (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), "i64", True);
               R64 : constant String := Emit_Int_Convert (Ctx, To_String (RV.Reg), To_String (RV.Pir_Type), "i64", True);
               Out_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "sse");
               RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               PT  : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i64");
            begin
               if Subp_Low = """+""" then
                  Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = add.i64 " & L64 & ", " & R64);
               elsif Subp_Low = """-""" then
                  Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = sub.i64 " & L64 & ", " & R64);
               else
                  declare
                     ZR : constant String := Pir_Emit.Next_Reg (Ctx.E, "ssez");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, ZR & " = cmp_le_s.i64 " & R64 & ", 0");
                     Emit_Check_Fail_If (Ctx, ZR, Constraint_Error_Tag (Ctx));
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = rem_u.i64 " & L64 & ", " & R64);
                  end;
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Ret_T;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := 8;
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Out_R, "i64", PT, True));
               return Res;
            end;
         elsif Subp_Low = "to_address" or else Subp_Low = "to_integer" then
            Handled := True;
            declare
               AV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               PT  : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i64");
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Ret_T;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := 8;
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, True));
               return Res;
            end;
         end if;
      end if;

      if Pkg_Path = "system.address_to_access_conversions" then
         Handled := True;
         declare
            AE  : constant Node_Id := (if Natural (Formals.Length) >= 1 then Effective_Actual (Formals.Element (1)) else Nil_Node_Id);
            AV  : constant Expr_Val := Emit_Expr (Ctx, AE);
            DTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
            PT  : constant String := To_String (DTI.Pir_Type);
         begin
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := Ret_T;
            Res.Pir_Type := To_Unbounded_String (PT);
            Res.Align    := 8;
            Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, True));
            return Res;
         end;
      end if;

      -- =====================================================================
      -- 4. Interfaces: Shifts & Rotates, Interfaces.C, Interfaces.C.Strings
      -- =====================================================================
      if Pkg_Path = "interfaces"
        and then (Subp_Low = "shift_left" or else Subp_Low = "shift_right"
                  or else Subp_Low = "shift_right_arithmetic"
                  or else Subp_Low = "rotate_left" or else Subp_Low = "rotate_right")
      then
         Handled := True;
         declare
            VE    : constant Node_Id := Effective_Actual (Formals.Element (1));
            AE    : constant Node_Id := Effective_Actual (Formals.Element (2));
            VV    : constant Expr_Val := Emit_Expr (Ctx, VE, Ret_T);
            AV    : constant Expr_Val := Emit_Expr (Ctx, AE);
            PT    : constant String := To_String (VV.Pir_Type);
            Bits  : constant Natural := Int_Bits_Of_Pir (PT);
            Amt32 : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i32", True);
            Out_R : Unbounded_String;
         begin
            if Subp_Low = "shift_left" or else Subp_Low = "shift_right" then
               declare
                  Amt : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, True);
                  Op  : constant String := (if Subp_Low = "shift_left" then "shl." else "shr.");
                  Sh  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sh");
                  Oob : constant String := Pir_Emit.Next_Reg (Ctx.E, "soob");
                  Z   : constant String := Emit_Int_Const (Ctx, 0, PT, "z");
                  Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "sr");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Sh  & " = " & Op & PT & " " & To_String (VV.Reg) & ", " & Amt);
                  Pir_Emit.Emit_Inst (Ctx.E, Oob & " = cmp_ge_u.i32 " & Amt32 & ", " & Pir_Emit.Img (Bits));
                  Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select." & PT & " " & Oob & ", " & Z & ", " & Sh);
                  Out_R := To_Unbounded_String (Sel);
               end;
            elsif Subp_Low = "shift_right_arithmetic" then
               declare
                  Amt   : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, True);
                  Oob   : constant String := Pir_Emit.Next_Reg (Ctx.E, "saoob");
                  Max_S : constant String := Emit_Int_Const (Ctx, Integer_64 (Bits - 1), PT, "sam");
                  Clmp  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sac");
                  Sr    : constant String := Pir_Emit.Next_Reg (Ctx.E, "sar");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Oob  & " = cmp_ge_u.i32 " & Amt32 & ", " & Pir_Emit.Img (Bits));
                  Pir_Emit.Emit_Inst (Ctx.E, Clmp & " = select." & PT & " " & Oob & ", " & Max_S & ", " & Amt);
                  Pir_Emit.Emit_Inst (Ctx.E, Sr   & " = sar." & PT & " " & To_String (VV.Reg) & ", " & Clmp);
                  Out_R := To_Unbounded_String (Sr);
               end;
            else
               -- Rotate_Left / Rotate_Right
               declare
                  Amt  : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), PT, True);
                  Mask : constant String := Emit_Int_Const (Ctx, Integer_64 (Bits - 1), PT, "rmk");
                  BitsC : constant String := Emit_Int_Const (Ctx, Integer_64 (Bits), PT, "rbt");
                  K    : constant String := Pir_Emit.Next_Reg (Ctx.E, "rk");
                  SubB : constant String := Pir_Emit.Next_Reg (Ctx.E, "rsb");
                  Inv  : constant String := Pir_Emit.Next_Reg (Ctx.E, "riv");
                  S1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rs1");
                  S2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rs2");
                  Rot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rot");
                  IsZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rz");
                  Sel  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rsel");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, K    & " = and." & PT & " " & Amt & ", " & Mask);
                  Pir_Emit.Emit_Inst (Ctx.E, SubB & " = sub." & PT & " " & BitsC & ", " & K);
                  Pir_Emit.Emit_Inst (Ctx.E, Inv  & " = and." & PT & " " & SubB & ", " & Mask);
                  if Subp_Low = "rotate_left" then
                     Pir_Emit.Emit_Inst (Ctx.E, S1 & " = shl." & PT & " " & To_String (VV.Reg) & ", " & K);
                     Pir_Emit.Emit_Inst (Ctx.E, S2 & " = shr." & PT & " " & To_String (VV.Reg) & ", " & Inv);
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, S1 & " = shr." & PT & " " & To_String (VV.Reg) & ", " & K);
                     Pir_Emit.Emit_Inst (Ctx.E, S2 & " = shl." & PT & " " & To_String (VV.Reg) & ", " & Inv);
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, Rot & " = or." & PT & " " & S1 & ", " & S2);
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq." & PT & " " & K & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select." & PT & " " & IsZ & ", " & To_String (VV.Reg) & ", " & Rot);
                  Out_R := To_Unbounded_String (Sel);
               end;
            end if;
            Res.Kind     := EK_Scalar;
            Res.Ada_Type := Ret_T;
            Res.Pir_Type := To_Unbounded_String (PT);
            Res.Align    := VV.Align;
            Res.Reg      := Out_R;
            return Res;
         end;
      end if;

      -- 4b. Interfaces.C
      if Pkg_Path = "interfaces.c" then
         declare
            procedure Emit_Find_Nul (Ptr_R, Len64 : String; Out_Idx64 : out Unbounded_String; Out_Found : out Unbounded_String) is
               Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "cn_lp");
               Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "cn_bd");
               Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "cn_dn");
               Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cni");
               Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnc");
               EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnp");
               Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnb");
               IsZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnz");
               Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnn");
               ResI : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnri");
               ResF : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnrf");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Len64);
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(" & Len64 & ", 0)");
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & Ptr_R & ", " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i8 " & EP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.i8 " & Ch & ", 0");
               Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "br " & IsZ & ", " & Dn & "(" & Idx & ", 1), " & Lp & "(" & Nxt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn, ResI & ": i64, " & ResF & ": i8");
               Out_Idx64 := To_Unbounded_String (ResI);
               Out_Found := To_Unbounded_String (ResF);
            end Emit_Find_Nul;
         begin
            if Subp_Low = "is_nul_terminated" then
               Handled := True;
               declare
                  AV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  SP, SL, NIdx, NFnd : Unbounded_String;
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Emit_Find_Nul (To_String (SP), To_String (SL), NIdx, NFnd);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := NFnd;
                  return Res;
               end;
            elsif Subp_Low = "length" then
               Handled := True;
               declare
                  AV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  SP, SL, NIdx, NFnd : Unbounded_String;
                  NotF : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnnf");
                  RTI  : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
                  PT   : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i64");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Emit_Find_Nul (To_String (SP), To_String (SL), NIdx, NFnd);
                  Pir_Emit.Emit_Inst (Ctx.E, NotF & " = cmp_eq.i8 " & To_String (NFnd) & ", 0");
                  Emit_Check_Fail_If (Ctx, NotF, "@__ada_exc_terminator_error");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String (PT); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (NIdx), "i64", PT, True));
                  return Res;
               end;
            elsif Subp_Low = "to_c" then
               Handled := True;
               declare
                  IV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "item"));
               begin
                  if Is_Func and then IV.Kind = EK_Scalar then
                     Res := IV;
                     Res.Ada_Type := Ret_T;
                     return Res;
                  else
                     declare
                        AE   : constant Node_Id := Formal_By_Name (Formals, "append_nul");
                        AppN : constant String :=
                          (if Node_Valid (AE) then To_String (Emit_Expr (Ctx, AE).Reg) else "1");
                        App64 : constant String := Emit_Int_Convert (Ctx, AppN, "i8", "i64", True);
                        SP, SL : Unbounded_String;
                        Tot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctot");
                        NulP : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnul");
                        DoN  : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_n");
                        DnN  : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_d");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                        Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & To_String (SL) & ", " & App64);
                        if Is_Func then
                           declare
                              Buf  : Unbounded_String;
                              Last : constant String := Pir_Emit.Next_Reg (Ctx.E, "clst");
                              Z64  : constant String := Emit_Int_Const (Ctx, 0, "i64", "cz");
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Tot & ", 1", "ptr", Buf, Nounwind => True);
                              Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (SP) & ", " & To_String (SL) & ", align 1");
                              Pir_Emit.Emit_Term (Ctx.E, "br " & AppN & ", " & DoN & ", " & DnN);
                              Pir_Emit.Emit_Label (Ctx.E, DoN);
                              Pir_Emit.Emit_Inst (Ctx.E, NulP & " = ptr_add.i64 " & To_String (Buf) & ", " & To_String (SL));
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i8 0, " & NulP & ", align 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnN);
                              Pir_Emit.Emit_Label (Ctx.E, DnN);
                              Pir_Emit.Emit_Inst (Ctx.E, Last & " = sub.i64 " & Tot & ", 1");
                              Res.Kind := EK_Slice;
                              Res.Reg := Buf;
                              Res.Ada_Type := Ret_T;
                              Res.Pir_Type := To_Unbounded_String ("ptr");
                              Res.Align := 1;
                              Res.NDims := 1;
                              Res.First_Regs (1) := To_Unbounded_String (Z64);
                              Res.Last_Regs (1)  := To_Unbounded_String (Last);
                              return Res;
                           end;
                        else
                           declare
                              TL  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "target"));
                              CL  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "count"));
                              TP, TLen : Unbounded_String;
                              Too : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctoo");
                              CTI : constant Type_Info := Get_Type_Info (Ctx, CL.Ada_Type);
                           begin
                              Get_Str_Ptr_Len64 (Ctx, TL, TP, TLen);
                              Pir_Emit.Emit_Inst (Ctx.E, Too & " = cmp_gt_s.i64 " & Tot & ", " & To_String (TLen));
                              Emit_Check_Fail_If (Ctx, Too, Constraint_Error_Tag (Ctx));
                              Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (TP) & ", " & To_String (SP) & ", " & To_String (SL) & ", align 1");
                              Pir_Emit.Emit_Term (Ctx.E, "br " & AppN & ", " & DoN & ", " & DnN);
                              Pir_Emit.Emit_Label (Ctx.E, DoN);
                              Pir_Emit.Emit_Inst (Ctx.E, NulP & " = ptr_add.i64 " & To_String (TP) & ", " & To_String (SL));
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i8 0, " & NulP & ", align 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnN);
                              Pir_Emit.Emit_Label (Ctx.E, DnN);
                              declare
                                 CV : constant String := Emit_Int_Convert (Ctx, Tot, "i64", To_String (CTI.Pir_Type), True);
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, "store." & To_String (CTI.Pir_Type) & " " & CV & ", " & To_String (CL.Reg) & ", align " & Pir_Emit.Img (CTI.Align));
                              end;
                              return Res;
                           end;
                        end if;
                     end;
                  end if;
               end;
            elsif Subp_Low = "to_ada" then
               Handled := True;
               declare
                  IV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "item"));
               begin
                  if Is_Func and then IV.Kind = EK_Scalar then
                     Res := IV;
                     Res.Ada_Type := Ret_T;
                     return Res;
                  else
                     declare
                        TE   : constant Node_Id := Formal_By_Name (Formals, "trim_nul");
                        TrmN : constant String :=
                          (if Node_Valid (TE) then To_String (Emit_Expr (Ctx, TE).Reg) else "1");
                        SP, SL, NIdx, NFnd : Unbounded_String;
                        NotF : constant String := Pir_Emit.Next_Reg (Ctx.E, "tanf");
                        Need : constant String := Pir_Emit.Next_Reg (Ctx.E, "tand");
                        OutL : constant String := Pir_Emit.Next_Reg (Ctx.E, "taol");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                        Emit_Find_Nul (To_String (SP), To_String (SL), NIdx, NFnd);
                        Pir_Emit.Emit_Inst (Ctx.E, NotF & " = cmp_eq.i8 " & To_String (NFnd) & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, Need & " = and.i8 " & TrmN & ", " & NotF);
                        Emit_Check_Fail_If (Ctx, Need, "@__ada_exc_terminator_error");
                        Pir_Emit.Emit_Inst (Ctx.E, OutL & " = select.i64 " & TrmN & ", " & To_String (NIdx) & ", " & To_String (SL));
                        if Is_Func then
                           declare
                              Buf : Unbounded_String;
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", OutL & ", 1", "ptr", Buf, Nounwind => True);
                              Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (SP) & ", " & OutL & ", align 1");
                              return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, OutL, "i64", "i32", False));
                           end;
                        else
                           declare
                              TL  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "target"));
                              CL  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "count"));
                              TP, TLen : Unbounded_String;
                              Too : constant String := Pir_Emit.Next_Reg (Ctx.E, "tatoo");
                              CTI : constant Type_Info := Get_Type_Info (Ctx, CL.Ada_Type);
                           begin
                              Get_Str_Ptr_Len64 (Ctx, TL, TP, TLen);
                              Pir_Emit.Emit_Inst (Ctx.E, Too & " = cmp_gt_s.i64 " & OutL & ", " & To_String (TLen));
                              Emit_Check_Fail_If (Ctx, Too, Constraint_Error_Tag (Ctx));
                              Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (TP) & ", " & To_String (SP) & ", " & OutL & ", align 1");
                              declare
                                 CV : constant String := Emit_Int_Convert (Ctx, OutL, "i64", To_String (CTI.Pir_Type), False);
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, "store." & To_String (CTI.Pir_Type) & " " & CV & ", " & To_String (CL.Reg) & ", align " & Pir_Emit.Img (CTI.Align));
                              end;
                              return Res;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- 4c. Interfaces.C.Strings
      if Pkg_Path = "interfaces.c.strings" then
         declare
            function Deref_Err_Tag return String is
               Pkg : constant Node_Id := Get_Node (Eff_Decl).Parent;
            begin
               if Node_Valid (Pkg) then
                  for I in 1 .. List_Length (Get_Node (Pkg).L1) loop
                     declare
                        D  : constant Node_Id := List_Item (Get_Node (Pkg).L1, I);
                        DN : constant Node_Id := First_Def_Name (D);
                     begin
                        if Get_Node (D).Decl_Kind = An_Exception_Declaration
                          and then Node_Valid (DN)
                          and then To_Lower (Name_Text (Get_Node (DN).Name)) = "dereference_error"
                        then
                           return Get_Exc_Tag (Ctx, D);
                        end if;
                     end;
                  end loop;
               end if;
               return Constraint_Error_Tag (Ctx);
            end Deref_Err_Tag;

            Dummy : Unbounded_String;
         begin
            if Subp_Low = "new_string" or else Subp_Low = "new_char_array" then
               Handled := True;
               declare
                  AV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  SP, SL : Unbounded_String;
                  Tot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csn");
                  Mem  : Unbounded_String;
                  NulP : constant String := Pir_Emit.Next_Reg (Ctx.E, "csz");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & To_String (SL) & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Tot, "ptr", Mem, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (SP) & ", " & To_String (SL) & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, NulP & " = ptr_add.i64 " & To_String (Mem) & ", " & To_String (SL));
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i8 0, " & NulP & ", align 1");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
                  Res.Reg := Mem;
                  return Res;
               end;
            elsif Subp_Low = "strlen" then
               Handled := True;
               declare
                  AV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  Ptr : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "ptr", True);
                  IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "csnl");
                  L32 : Unbounded_String;
                  RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
                  PT  : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i64");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.ptr " & Ptr & ", null");
                  Emit_Check_Fail_If (Ctx, IsZ, Deref_Err_Tag);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", Ptr, "i32", L32, Nounwind => True);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String (PT); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L32), "i32", PT, True));
                  return Res;
               end;
            elsif Subp_Low = "free" then
               Handled := True;
               declare
                  LV    : constant Expr_Val := Emit_LValue (Ctx, Effective_Actual (Formals.Element (1)));
                  Ptr_V : constant String := Pir_Emit.Next_Reg (Ctx.E, "csf");
                  NZ    : constant String := Pir_Emit.Next_Reg (Ctx.E, "csnz");
                  Do_F  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_df");
                  Done  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_dn");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Ptr_V & " = load.ptr " & To_String (LV.Reg) & ", align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, NZ & " = cmp_ne.ptr " & Ptr_V & ", null");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Do_F & ", " & Done);
                  Pir_Emit.Emit_Label (Ctx.E, Do_F);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_free", Ptr_V, "void", Dummy, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, " & To_String (LV.Reg) & ", align 8");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done);
                  Pir_Emit.Emit_Label (Ctx.E, Done);
                  return Res;
               end;
            elsif Subp_Low = "value" then
               Handled := True;
               declare
                  AV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "item"));
                  LE   : constant Node_Id := Formal_By_Name (Formals, "length");
                  Ptr  : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "ptr", True);
                  IsZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csvz");
                  SL32 : Unbounded_String;
                  Len64 : Unbounded_String;
                  Is_Str : constant Boolean := (Ctx.Sem /= null and then Base_Type_Decl (Ret_T) = Base_Type_Decl (Ctx.Sem.Std.String_Decl));
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.ptr " & Ptr & ", null");
                  Emit_Check_Fail_If (Ctx, IsZ, Deref_Err_Tag);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", Ptr, "i32", SL32, Nounwind => True);
                  Len64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (SL32), "i32", True));
                  if Node_Valid (LE) then
                     declare
                        LV  : constant Expr_Val := Emit_Expr (Ctx, LE);
                        L64 : constant String := Emit_Int_Convert (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), "i64", True);
                        MinL : constant String := Pir_Emit.Next_Reg (Ctx.E, "csvm");
                     begin
                        if Is_Str then
                           Pir_Emit.Emit_Inst (Ctx.E, MinL & " = min_s.i64 " & To_String (Len64) & ", " & L64);
                           Len64 := To_Unbounded_String (MinL);
                        else
                           Len64 := To_Unbounded_String (L64);
                        end if;
                     end;
                  elsif not Is_Str then
                     -- Value (Item) returning char_array includes trailing nul!
                     declare
                        Plus1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csv1");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Plus1 & " = add.i64 " & To_String (Len64) & ", 1");
                        Len64 := To_Unbounded_String (Plus1);
                     end;
                  end if;
                  declare
                     Buf : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (Len64) & ", 1", "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & Ptr & ", " & To_String (Len64) & ", align 1");
                     if Is_Str then
                        return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, To_String (Len64), "i64", "i32", False));
                     else
                        declare
                           Z64  : constant String := Emit_Int_Const (Ctx, 0, "i64", "csv0");
                           Last : constant String := Pir_Emit.Next_Reg (Ctx.E, "csvl");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Last & " = sub.i64 " & To_String (Len64) & ", 1");
                           Res.Kind := EK_Slice; Res.Reg := Buf; Res.Ada_Type := Ret_T;
                           Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 1; Res.NDims := 1;
                           Res.First_Regs (1) := To_Unbounded_String (Z64);
                           Res.Last_Regs (1)  := To_Unbounded_String (Last);
                           return Res;
                        end;
                     end if;
                  end;
               end;
            elsif Subp_Low = "to_chars_ptr" then
               Handled := True;
               declare
                  AV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "item"));
                  NCE  : constant Node_Id := Formal_By_Name (Formals, "nul_check");
                  NC   : constant String := (if Node_Valid (NCE) then To_String (Emit_Expr (Ctx, NCE).Reg) else "0");
                  Ptr  : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "ptr", True);
                  NZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpnz");
                  NonN : constant String := Pir_Emit.Next_Label (Ctx.E, "tcp_nn");
                  Done : constant String := Pir_Emit.Next_Label (Ctx.E, "tcp_dn");
                  OutP : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpr");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, NZ & " = cmp_ne.ptr " & Ptr & ", null");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & NonN & ", " & Done & "(null)");
                  Pir_Emit.Emit_Label (Ctx.E, NonN);
                  declare
                     Unp  : Expr_Val;
                     DP   : Unbounded_String;
                     Len64 : Unbounded_String;
                     Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "tcp_lp");
                     Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "tcp_bd");
                     ChkD : constant String := Pir_Emit.Next_Label (Ctx.E, "tcp_cd");
                     Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpi");
                     Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpc");
                     EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpep");
                     Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpch");
                     IsZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpz");
                     Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpn");
                     Fnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpf");
                     NotF : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpnf");
                     Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcpb");
                  begin
                     A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Ptr, Designated_Type (AV.Ada_Type), Unp);
                     Get_Str_Ptr_Len64 (Ctx, Unp, DP, Len64);
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                     Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                     Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (Len64));
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & ChkD & "(0)");
                     Pir_Emit.Emit_Label (Ctx.E, Bd);
                     Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & To_String (DP) & ", " & Idx);
                     Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i8 " & EP & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.i8 " & Ch & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & IsZ & ", " & ChkD & "(1), " & Lp & "(" & Nxt & ")");
                     Pir_Emit.Emit_Label (Ctx.E, ChkD, Fnd & ": i8");
                     Pir_Emit.Emit_Inst (Ctx.E, NotF & " = cmp_eq.i8 " & Fnd & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = and.i8 " & NC & ", " & NotF);
                     Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_terminator_error");
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & To_String (DP) & ")");
                  end;
                  Pir_Emit.Emit_Label (Ctx.E, Done, OutP & ": ptr");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (OutP);
                  return Res;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 5. Ada.Text_IO & Text_IO & Generic I/O Subpackages
      -- =====================================================================
      if Pkg_Path = "ada.text_io" or else Pkg_Path = "text_io" then
         declare
            Dummy : Unbounded_String;
         begin
            if Subp_Low = "put" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  IE    : constant Node_Id := Formal_By_Name (Formals, "item");
                  IV    : constant Expr_Val := Emit_Expr (Ctx, IE);
                  ITI   : constant Type_Info := Get_Type_Info (Ctx, IV.Ada_Type);
               begin
                  if ITI.Kind = TK_Scalar then
                     declare
                        C32 : constant String := Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "i32", True);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_char", F_Reg & ", " & C32, "void", Dummy);
                     end;
                  else
                     declare
                        SP : Unbounded_String;
                        SL : Unbounded_String;
                     begin
                        Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_str", F_Reg & ", " & To_String (SP) & ", " & To_String (SL), "void", Dummy);
                     end;
                  end if;
                  return Res;
               end;

            elsif Subp_Low = "put_line" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  IE    : constant Node_Id := Formal_By_Name (Formals, "item");
                  IV    : constant Expr_Val := Emit_Expr (Ctx, IE);
                  SP    : Unbounded_String;
                  SL    : Unbounded_String;
               begin
                  Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_line", F_Reg & ", " & To_String (SP) & ", " & To_String (SL), "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "new_line" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  SE    : constant Node_Id := Formal_By_Name (Formals, "spacing");
                  Sp32  : Unbounded_String := To_Unbounded_String ("1");
               begin
                  if Node_Valid (SE) then
                     declare
                        SV : constant Expr_Val := Emit_Expr (Ctx, SE);
                     begin
                        Sp32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), "i32", False));
                     end;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_new_line", F_Reg & ", " & To_String (Sp32), "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "skip_line" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (True);
                  SE    : constant Node_Id := Formal_By_Name (Formals, "spacing");
                  Sp32  : Unbounded_String := To_Unbounded_String ("1");
               begin
                  if Node_Valid (SE) then
                     declare
                        SV : constant Expr_Val := Emit_Expr (Ctx, SE);
                     begin
                        Sp32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), "i32", False));
                     end;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_skip_line", F_Reg & ", " & To_String (Sp32), "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "flush" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_flush", F_Reg, "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "get" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (True);
                  IE    : constant Node_Id := Formal_By_Name (Formals, "item");
                  LV    : constant Expr_Val := Emit_LValue (Ctx, IE);
                  LTI   : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
               begin
                  if LTI.Kind = TK_Scalar then
                     declare
                        C32 : Unbounded_String;
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", C32);
                        declare
                           Ch : constant String := Emit_Int_Convert (Ctx, To_String (C32), "i32", To_String (LTI.Pir_Type), True);
                        begin
                           Pir_Emit.Emit_Inst
                             (Ctx.E, "store." & To_String (LTI.Pir_Type) & " " & Ch
                              & ", " & To_String (LV.Reg) & ", align " & Pir_Emit.Img (LTI.Align));
                        end;
                     end;
                  else
                     -- Get (Item : out String) -> read exact Length characters
                     declare
                        SP  : Unbounded_String;
                        SL  : Unbounded_String;
                        Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "gs_lp");
                        Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "gs_bd");
                        Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "gs_dn");
                        Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "gi");
                        Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "gc");
                        C32 : Unbounded_String;
                        C8  : constant String := Pir_Emit.Next_Reg (Ctx.E, "gb");
                        CP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "gp");
                        Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "gn");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, LV, SP, SL);
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                        Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                        Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                        Pir_Emit.Emit_Label (Ctx.E, Bd);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", C32);
                        Pir_Emit.Emit_Inst (Ctx.E, C8  & " = trunc.i8 " & To_String (C32));
                        Pir_Emit.Emit_Inst (Ctx.E, CP  & " = ptr_add.i64 " & To_String (SP) & ", " & Idx);
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & C8 & ", " & CP & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                        Pir_Emit.Emit_Label (Ctx.E, Dn);
                     end;
                  end if;
                  return Res;
               end;

            elsif Subp_Low = "get_line" then
               Handled := True;
               declare
                  F_Reg  : constant String := Eval_File_Or_Default (True);
                  IE     : constant Node_Id := Formal_By_Name (Formals, "item");
                  LE     : constant Node_Id := Formal_By_Name (Formals, "last");
                  ILV    : constant Expr_Val := Emit_LValue (Ctx, IE);
                  LLV    : constant Expr_Val := Emit_LValue (Ctx, LE);
                  F64    : Unbounded_String;
                  L64    : Unbounded_String;
                  NRead  : Unbounded_String;
               begin
                  A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, ILV, 1, F64, L64);
                  declare
                     ML : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
                     Adj : constant String := Pir_Emit.Next_Reg (Ctx.E, "gl_a");
                     Lst : constant String := Pir_Emit.Next_Reg (Ctx.E, "gl_l");
                     LTI : constant Type_Info := Get_Type_Info (Ctx, LLV.Ada_Type);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_line", F_Reg & ", " & To_String (ILV.Reg) & ", " & ML, "i64", NRead);
                     -- Last := Item'First + NRead - 1
                     Pir_Emit.Emit_Inst (Ctx.E, Adj & " = add.i64 " & To_String (F64) & ", " & To_String (NRead));
                     Pir_Emit.Emit_Inst (Ctx.E, Lst & " = sub.i64 " & Adj & ", 1");
                     declare
                        Out_L : constant String := Emit_Int_Convert (Ctx, Lst, "i64", To_String (LTI.Pir_Type), False);
                     begin
                        Pir_Emit.Emit_Inst
                          (Ctx.E, "store." & To_String (LTI.Pir_Type) & " " & Out_L
                           & ", " & To_String (LLV.Reg) & ", align " & Pir_Emit.Img (LTI.Align));
                     end;
                  end;
                  return Res;
               end;

            elsif Subp_Low = "end_of_line" or else Subp_Low = "end_of_file" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (True);
                  Fn    : constant String := (if Subp_Low = "end_of_line" then "@__ada_tio_eol" else "@__ada_tio_eof");
                  R32   : Unbounded_String;
                  B     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ef");
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, F_Reg, "i32", R32);
                  Pir_Emit.Emit_Inst (Ctx.E, B & " = cmp_ne.i32 " & To_String (R32) & ", 0");
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := Bool_T;
                  Res.Pir_Type := To_Unbounded_String ("i8");
                  Res.Align    := 1;
                  Res.Reg      := To_Unbounded_String (B);
                  return Res;
               end;

            elsif Subp_Low = "create" or else Subp_Low = "open" then
               Handled := True;
               declare
                  FE   : constant Node_Id := Formal_By_Name (Formals, "file");
                  ME   : constant Node_Id := Formal_By_Name (Formals, "mode");
                  NE   : constant Node_Id := Formal_By_Name (Formals, "name");
                  FLV  : constant Expr_Val := Emit_LValue (Ctx, FE);
                  MV   : constant Expr_Val := (if Node_Valid (ME) then Emit_Expr (Ctx, ME) else (others => <>));
                  M32  : constant String :=
                    (if Node_Valid (ME) then Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", True)
                     else Emit_Int_Const (Ctx, 1, "i32", "md"));
                  NP   : Unbounded_String := To_Unbounded_String ("null");
                  NL32 : Unbounded_String := To_Unbounded_String ("0");
                  Fn   : constant String := (if Subp_Low = "create" then "@__ada_tio_create" else "@__ada_tio_open");
                  FH   : Unbounded_String;
               begin
                  if Node_Valid (NE) then
                     declare
                        NV  : constant Expr_Val := Emit_Expr (Ctx, NE);
                        NL64 : Unbounded_String;
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NV, NP, NL64);
                        NL32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (NL64), "i64", "i32", False));
                     end;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, Fn, M32 & ", " & To_String (NP) & ", " & To_String (NL32), "i64", FH);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (FH) & ", " & To_String (FLV.Reg) & ", align 8");
                  return Res;
               end;

            elsif Subp_Low = "close" or else Subp_Low = "delete" then
               Handled := True;
               declare
                  FE  : constant Node_Id := Formal_By_Name (Formals, "file");
                  FLV : constant Expr_Val := Emit_LValue (Ctx, FE);
                  FH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fh");
                  Fn  : constant String := (if Subp_Low = "close" then "@__ada_tio_close" else "@__ada_tio_delete");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  Emit_Call_Or_Invoke (Ctx, Fn, FH, "void", Dummy);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & To_String (FLV.Reg) & ", align 8");
                  return Res;
               end;

            elsif Subp_Low = "reset" then
               Handled := True;
               declare
                  FE  : constant Node_Id := Formal_By_Name (Formals, "file");
                  ME  : constant Node_Id := Formal_By_Name (Formals, "mode");
                  FLV : constant Expr_Val := Emit_LValue (Ctx, FE);
                  FH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fh");
                  M32 : Unbounded_String := To_Unbounded_String ("-1");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  if Node_Valid (ME) then
                     declare
                        MV : constant Expr_Val := Emit_Expr (Ctx, ME);
                     begin
                        M32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", True));
                     end;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_reset", FH & ", " & To_String (M32), "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "is_open" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  R32   : Unbounded_String;
                  B     : constant String := Pir_Emit.Next_Reg (Ctx.E, "io");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_is_open", F_Reg, "i32", R32, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, B & " = cmp_ne.i32 " & To_String (R32) & ", 0");
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := Bool_T;
                  Res.Pir_Type := To_Unbounded_String ("i8");
                  Res.Align    := 1;
                  Res.Reg      := To_Unbounded_String (B);
                  return Res;
               end;

            elsif Subp_Low = "mode" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  R32   : Unbounded_String;
                  RTI   : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_mode", F_Reg, "i32", R32);
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := Ret_T;
                  Res.Pir_Type := RTI.Pir_Type;
                  Res.Align    := RTI.Align;
                  Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R32), "i32", To_String (RTI.Pir_Type), True));
                  return Res;
               end;

            elsif Subp_Low = "standard_input" or else Subp_Low = "standard_output" or else Subp_Low = "standard_error"
              or else Subp_Low = "current_input" or else Subp_Low = "current_output" or else Subp_Low = "current_error"
            then
               Handled := True;
               declare
                  Fn : constant String :=
                    (if Subp_Low = "standard_input" then "@__ada_tio_std_in"
                     elsif Subp_Low = "standard_output" then "@__ada_tio_std_out"
                     elsif Subp_Low = "standard_error" then "@__ada_tio_std_err"
                     elsif Subp_Low = "current_input" then "@__ada_tio_cur_in"
                     elsif Subp_Low = "current_output" then "@__ada_tio_cur_out"
                     else "@__ada_tio_cur_err");
                  FH : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, "", "i64", FH, Nounwind => True);
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := Ret_T;
                  Res.Pir_Type := To_Unbounded_String ("i64");
                  Res.Align    := 8;
                  Res.Reg      := FH;
                  return Res;
               end;

            elsif Subp_Low = "set_input" or else Subp_Low = "set_output" or else Subp_Low = "set_error" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  Fn    : constant String :=
                    (if Subp_Low = "set_input" then "@__ada_tio_set_in"
                     elsif Subp_Low = "set_output" then "@__ada_tio_set_out"
                     else "@__ada_tio_set_err");
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, F_Reg, "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "set_col" or else Subp_Low = "set_line" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  TV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "to"));
                  T64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), False);
                  Fn    : constant String := (if Subp_Low = "set_col" then "@__ada_tio_set_col" else "@__ada_tio_set_line");
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, F_Reg & ", " & T64, "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "col" or else Subp_Low = "line" or else Subp_Low = "page" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  Fn    : constant String :=
                    (if Subp_Low = "col" then "@__ada_tio_col"
                     elsif Subp_Low = "line" then "@__ada_tio_line"
                     else "@__ada_tio_page");
                  R64   : Unbounded_String;
                  RTI   : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
                  PT    : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i32");
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, F_Reg, "i64", R64);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String (PT); Res.Align := RTI.Align;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R64), "i64", PT, False));
                  return Res;
               end;

            elsif Subp_Low = "name" or else Subp_Low = "form" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  Fn    : constant String := (if Subp_Low = "name" then "@__ada_tio_name" else "@__ada_tio_form");
                  CS    : Unbounded_String;
                  Len   : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, F_Reg, "ptr", CS);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", To_String (CS), "i32", Len, Nounwind => True);
                  return Make_Str_Slice (Ctx, To_String (CS), To_String (Len));
               end;
            end if;
         end;
      end if;

      -- Ada.Text_IO.Integer_IO / Modular_IO / Float_IO / Fixed_IO / Decimal_IO / Enumeration_IO
      if Pkg_Path = "ada.text_io.integer_io" or else Pkg_Path = "ada.integer_text_io"
        or else Pkg_Path = "ada.text_io.modular_io"
        or else Pkg_Path = "ada.text_io.float_io" or else Pkg_Path = "ada.float_text_io"
        or else Pkg_Path = "ada.text_io.fixed_io" or else Pkg_Path = "ada.text_io.decimal_io"
        or else Pkg_Path = "ada.text_io.enumeration_io"
      then
         declare
            Is_Mod  : constant Boolean := (Pkg_Path = "ada.text_io.modular_io");
            Is_Fix  : constant Boolean := (Pkg_Path = "ada.text_io.fixed_io" or else Pkg_Path = "ada.text_io.decimal_io");
            Is_Flt  : constant Boolean := (Pkg_Path = "ada.text_io.float_io" or else Pkg_Path = "ada.float_text_io" or else Is_Fix);
            Is_Enum : constant Boolean := (Pkg_Path = "ada.text_io.enumeration_io");
            Dummy   : Unbounded_String;
         begin
            if Subp_Low = "put" then
               Handled := True;
               declare
                  To_E  : constant Node_Id := Formal_By_Name (Formals, "to");
                  IE    : constant Node_Id := Formal_By_Name (Formals, "item");
                  IV    : constant Expr_Val := Emit_Expr (Ctx, IE);
               begin
                  if Node_Valid (To_E) then
                     -- String overload: Put (To : out String; Item : in Num/Enum; ...)
                     declare
                        TL   : constant Expr_Val := Emit_LValue (Ctx, To_E);
                        TP   : Unbounded_String;
                        TL64 : Unbounded_String;
                     begin
                        Get_Str_Ptr_Len64 (Ctx, TL, TP, TL64);
                        declare
                           TL32 : constant String := Emit_Int_Convert (Ctx, To_String (TL64), "i64", "i32", False);
                        begin
                           if Is_Flt then
                              declare
                                 F64 : constant String := Emit_Typed_Scalar_Convert
                                   (Ctx, To_String (IV.Reg), IV.Ada_Type, To_String (IV.Pir_Type),
                                    (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id), "f64", False);
                                 AE  : constant Node_Id := Explicit_Formal_By_Name (Formals, "aft");
                                 EE  : constant Node_Id := Explicit_Formal_By_Name (Formals, "exp");
                                 A32 : Unbounded_String := To_Unbounded_String ((if Is_Fix then "2" else "5"));
                                 E32 : Unbounded_String := To_Unbounded_String ((if Is_Fix then "0" else "3"));
                              begin
                                 if Node_Valid (AE) then
                                    declare
                                       AV : constant Expr_Val := Emit_Expr (Ctx, AE);
                                    begin
                                       A32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i32", False));
                                    end;
                                 end if;
                                 if Node_Valid (EE) then
                                    declare
                                       EV : constant Expr_Val := Emit_Expr (Ctx, EE);
                                    begin
                                       E32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), "i32", False));
                                    end;
                                 end if;
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_float_str", To_String (TP) & ", " & TL32 & ", " & F64 & ", " & To_String (A32) & ", " & To_String (E32), "void", Dummy);
                              end;
                           elsif Is_Enum then
                              declare
                                 Cnt  : Natural := 0;
                                 Tbl  : constant String := Ensure_Enum_Image_Table (Ctx, IV.Ada_Type, Cnt);
                                 PosR : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), IV.Ada_Type);
                                 P64  : constant String := Emit_Widen_To_I64 (Ctx, PosR, To_String (IV.Pir_Type), True);
                                 TA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "et");
                                 EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ep");
                                 CS   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ecs");
                                 L32  : Unbounded_String;
                                 SE   : constant Node_Id := Explicit_Formal_By_Name (Formals, "set");
                                 IsLo : Unbounded_String := To_Unbounded_String ("0");
                              begin
                                 if Node_Valid (SE) then
                                    declare
                                       SV : constant Expr_Val := Emit_Expr (Ctx, SE);
                                       S32 : constant String := Emit_Int_Convert (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), "i32", True);
                                       LoC : constant String := Pir_Emit.Next_Reg (Ctx.E, "elo");
                                    begin
                                       -- Type_Set: 0 = Lower_Case, 1 = Upper_Case
                                       Pir_Emit.Emit_Inst (Ctx.E, LoC & " = cmp_eq.i32 " & S32 & ", 0");
                                       IsLo := To_Unbounded_String (LoC);
                                    end;
                                 end if;
                                 Pir_Emit.Emit_Inst (Ctx.E, TA & " = addr " & Tbl);
                                 Pir_Emit.Emit_Inst (Ctx.E, EP & " = elem_ptr ptr, " & TA & ", " & P64);
                                 Pir_Emit.Emit_Inst (Ctx.E, CS & " = load.ptr " & EP & ", align 8");
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", CS, "i32", L32, Nounwind => True);
                                 declare
                                    L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (L32), "i32", False);
                                    Too : constant String := Pir_Emit.Next_Reg (Ctx.E, "etoo");
                                    FCh : constant String := Pir_Emit.Next_Reg (Ctx.E, "efch");
                                    IsQ : constant String := Pir_Emit.Next_Reg (Ctx.E, "efq");
                                    NotQ : constant String := Pir_Emit.Next_Reg (Ctx.E, "efnq");
                                    DoLo : constant String := Pir_Emit.Next_Reg (Ctx.E, "efdl");
                                    Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ep_lp");
                                    Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "ep_bd");
                                    Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "ep_dn");
                                    Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "epi");
                                    Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "epc");
                                    SP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eps");
                                    Ch  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epb");
                                    G1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epg1");
                                    G2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epg2");
                                    IsU : constant String := Pir_Emit.Next_Reg (Ctx.E, "epu");
                                    Cvt : constant String := Pir_Emit.Next_Reg (Ctx.E, "epcv");
                                    LoB : constant String := Pir_Emit.Next_Reg (Ctx.E, "eplb");
                                    OutB : constant String := Pir_Emit.Next_Reg (Ctx.E, "epob");
                                    DP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epd");
                                    Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "epn");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, Too & " = cmp_gt_s.i64 " & L64 & ", " & To_String (TL64));
                                    Emit_Check_Fail_If (Ctx, Too, "@__ada_exc_layout_error");
                                    Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (TP) & ", 32, " & To_String (TL64) & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, FCh & " = load.i8 " & CS & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, IsQ & " = cmp_eq.i8 " & FCh & ", 39");
                                    Pir_Emit.Emit_Inst (Ctx.E, NotQ & " = xor.i8 " & IsQ & ", 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, DoLo & " = and.i8 " & To_String (IsLo) & ", " & NotQ);
                                    Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                                    Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                                    Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & L64);
                                    Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                                    Pir_Emit.Emit_Label (Ctx.E, Bd);
                                    Pir_Emit.Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & CS & ", " & Idx);
                                    Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load.i8 " & SP & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, G1 & " = cmp_ge_u.i8 " & Ch & ", 65");
                                    Pir_Emit.Emit_Inst (Ctx.E, G2 & " = cmp_le_u.i8 " & Ch & ", 90");
                                    Pir_Emit.Emit_Inst (Ctx.E, IsU & " = and.i8 " & G1 & ", " & G2);
                                    Pir_Emit.Emit_Inst (Ctx.E, Cvt & " = and.i8 " & DoLo & ", " & IsU);
                                    Pir_Emit.Emit_Inst (Ctx.E, LoB & " = add.i8 " & Ch & ", 32");
                                    Pir_Emit.Emit_Inst (Ctx.E, OutB & " = select.i8 " & Cvt & ", " & LoB & ", " & Ch);
                                    Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (TP) & ", " & Idx);
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & OutB & ", " & DP & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                                    Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                                    Pir_Emit.Emit_Label (Ctx.E, Dn);
                                 end;
                              end;
                           else
                              declare
                                 BE     : constant Node_Id := Explicit_Formal_By_Name (Formals, "base");
                                 B32    : Unbounded_String := To_Unbounded_String ("10");
                                 Is_Uns : constant Boolean :=
                                   Is_Mod or else (Node_Valid (IV.Ada_Type) and then Get_Type_Info (Ctx, IV.Ada_Type).Is_Unsigned);
                                 V64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), Is_Uns);
                                 Fn     : constant String := (if Is_Uns then "@__ada_tio_put_uint_str" else "@__ada_tio_put_int_str");
                              begin
                                 if Node_Valid (BE) then
                                    declare
                                       BV : constant Expr_Val := Emit_Expr (Ctx, BE);
                                    begin
                                       B32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), "i32", False));
                                    end;
                                 end if;
                                 Emit_Call_Or_Invoke (Ctx, Fn, To_String (TP) & ", " & TL32 & ", " & V64 & ", " & To_String (B32), "void", Dummy);
                              end;
                           end if;
                        end;
                        return Res;
                     end;
                  end if;

                  -- File overload: Put ([File,] Item, ...)
                  declare
                     F_Reg : constant String := Eval_File_Or_Default (False);
                  begin
                     if Is_Flt then
                        declare
                           F64 : constant String := Emit_Typed_Scalar_Convert
                             (Ctx, To_String (IV.Reg), IV.Ada_Type, To_String (IV.Pir_Type),
                              (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id), "f64", False);
                           FE  : constant Node_Id := Explicit_Formal_By_Name (Formals, "fore");
                           AE  : constant Node_Id := Explicit_Formal_By_Name (Formals, "aft");
                           EE  : constant Node_Id := Explicit_Formal_By_Name (Formals, "exp");
                           F32 : Unbounded_String := To_Unbounded_String ("2");
                           A32 : Unbounded_String := To_Unbounded_String ((if Is_Fix then "2" else "5"));
                           E32 : Unbounded_String := To_Unbounded_String ((if Is_Fix then "0" else "3"));
                        begin
                           if Node_Valid (FE) then
                              declare
                                 FV : constant Expr_Val := Emit_Expr (Ctx, FE);
                              begin
                                 F32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), "i32", False));
                              end;
                           end if;
                           if Node_Valid (AE) then
                              declare
                                 AV : constant Expr_Val := Emit_Expr (Ctx, AE);
                              begin
                                 A32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i32", False));
                              end;
                           end if;
                           if Node_Valid (EE) then
                              declare
                                 EV : constant Expr_Val := Emit_Expr (Ctx, EE);
                              begin
                                 E32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), "i32", False));
                              end;
                           end if;
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_float", F_Reg & ", " & F64 & ", " & To_String (F32) & ", " & To_String (A32) & ", " & To_String (E32), "void", Dummy);
                        end;
                     elsif Is_Enum then
                        declare
                           Cnt  : Natural := 0;
                           Tbl  : constant String := Ensure_Enum_Image_Table (Ctx, IV.Ada_Type, Cnt);
                           PosR : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), IV.Ada_Type);
                           P64  : constant String := Emit_Widen_To_I64 (Ctx, PosR, To_String (IV.Pir_Type), True);
                           TA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "et");
                           EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ep");
                           CS   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ecs");
                           L32  : Unbounded_String;
                           WE   : constant Node_Id := Explicit_Formal_By_Name (Formals, "width");
                           SE   : constant Node_Id := Explicit_Formal_By_Name (Formals, "set");
                           W64  : Unbounded_String := To_Unbounded_String ("0");
                           IsLo : Unbounded_String := To_Unbounded_String ("0");
                        begin
                           if Node_Valid (WE) then
                              declare
                                 WV : constant Expr_Val := Emit_Expr (Ctx, WE);
                              begin
                                 W64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), False));
                              end;
                           end if;
                           if Node_Valid (SE) then
                              declare
                                 SV  : constant Expr_Val := Emit_Expr (Ctx, SE);
                                 S32 : constant String := Emit_Int_Convert (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), "i32", True);
                                 LoC : constant String := Pir_Emit.Next_Reg (Ctx.E, "elo");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, LoC & " = cmp_eq.i32 " & S32 & ", 0");
                                 IsLo := To_Unbounded_String (LoC);
                              end;
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, TA & " = addr " & Tbl);
                           Pir_Emit.Emit_Inst (Ctx.E, EP & " = elem_ptr ptr, " & TA & ", " & P64);
                           Pir_Emit.Emit_Inst (Ctx.E, CS & " = load.ptr " & EP & ", align 8");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", CS, "i32", L32, Nounwind => True);
                           declare
                              L64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (L32), "i32", False);
                              Buf  : Unbounded_String;
                              FCh  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efch");
                              IsQ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efq");
                              NotQ : constant String := Pir_Emit.Next_Reg (Ctx.E, "efnq");
                              DoLo : constant String := Pir_Emit.Next_Reg (Ctx.E, "efdl");
                              Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_lp");
                              Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_bd");
                              Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_dn");
                              PLp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_pl");
                              PBd  : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_pb");
                              PDn  : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_pd");
                              Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efi");
                              Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efc");
                              SP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efs");
                              Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efb");
                              G1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efg1");
                              G2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efg2");
                              IsU  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efu");
                              Cvt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efcv");
                              LoB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eflb");
                              OutB : constant String := Pir_Emit.Next_Reg (Ctx.E, "efob");
                              DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efd");
                              Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efn");
                              PI   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efpi");
                              PC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efpc");
                              PN   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efpn");
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", L64 & ", 1", "ptr", Buf, Nounwind => True);
                              Pir_Emit.Emit_Inst (Ctx.E, FCh & " = load.i8 " & CS & ", align 1");
                              Pir_Emit.Emit_Inst (Ctx.E, IsQ & " = cmp_eq.i8 " & FCh & ", 39");
                              Pir_Emit.Emit_Inst (Ctx.E, NotQ & " = xor.i8 " & IsQ & ", 1");
                              Pir_Emit.Emit_Inst (Ctx.E, DoLo & " = and.i8 " & To_String (IsLo) & ", " & NotQ);
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                              Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                              Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & L64);
                              Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                              Pir_Emit.Emit_Label (Ctx.E, Bd);
                              Pir_Emit.Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & CS & ", " & Idx);
                              Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load.i8 " & SP & ", align 1");
                              Pir_Emit.Emit_Inst (Ctx.E, G1 & " = cmp_ge_u.i8 " & Ch & ", 65");
                              Pir_Emit.Emit_Inst (Ctx.E, G2 & " = cmp_le_u.i8 " & Ch & ", 90");
                              Pir_Emit.Emit_Inst (Ctx.E, IsU & " = and.i8 " & G1 & ", " & G2);
                              Pir_Emit.Emit_Inst (Ctx.E, Cvt & " = and.i8 " & DoLo & ", " & IsU);
                              Pir_Emit.Emit_Inst (Ctx.E, LoB & " = add.i8 " & Ch & ", 32");
                              Pir_Emit.Emit_Inst (Ctx.E, OutB & " = select.i8 " & Cvt & ", " & LoB & ", " & Ch);
                              Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (Buf) & ", " & Idx);
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & OutB & ", " & DP & ", align 1");
                              Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                              Pir_Emit.Emit_Label (Ctx.E, Dn);
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_str", F_Reg & ", " & To_String (Buf) & ", " & L64, "void", Dummy);
                              -- Pad trailing spaces up to Width (RM A.10.10(11))
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & PLp & "(" & L64 & ")");
                              Pir_Emit.Emit_Label (Ctx.E, PLp, PI & ": i64");
                              Pir_Emit.Emit_Inst (Ctx.E, PC & " = cmp_lt_s.i64 " & PI & ", " & To_String (W64));
                              Pir_Emit.Emit_Term (Ctx.E, "br " & PC & ", " & PBd & ", " & PDn);
                              Pir_Emit.Emit_Label (Ctx.E, PBd);
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_char", F_Reg & ", 32", "void", Dummy);
                              Pir_Emit.Emit_Inst (Ctx.E, PN & " = add.i64 " & PI & ", 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & PLp & "(" & PN & ")");
                              Pir_Emit.Emit_Label (Ctx.E, PDn);
                           end;
                        end;
                     else
                        declare
                           WE     : constant Node_Id := Explicit_Formal_By_Name (Formals, "width");
                           BE     : constant Node_Id := Explicit_Formal_By_Name (Formals, "base");
                           W32    : Unbounded_String := To_Unbounded_String ("0");
                           B32    : Unbounded_String := To_Unbounded_String ("10");
                           Is_Uns : constant Boolean :=
                             Is_Mod or else (Node_Valid (IV.Ada_Type) and then Get_Type_Info (Ctx, IV.Ada_Type).Is_Unsigned);
                           V64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), Is_Uns);
                           Fn     : constant String := (if Is_Uns then "@__ada_tio_put_uint" else "@__ada_tio_put_int");
                        begin
                           if Node_Valid (WE) then
                              declare
                                 WV : constant Expr_Val := Emit_Expr (Ctx, WE);
                              begin
                                 W32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32", False));
                              end;
                           end if;
                           if Node_Valid (BE) then
                              declare
                                 BV : constant Expr_Val := Emit_Expr (Ctx, BE);
                              begin
                                 B32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), "i32", False));
                              end;
                           end if;
                           Emit_Call_Or_Invoke (Ctx, Fn, F_Reg & ", " & V64 & ", " & To_String (W32) & ", " & To_String (B32), "void", Dummy);
                        end;
                     end if;
                  end;
                  return Res;
               end;

            elsif Subp_Low = "get" then
               Handled := True;
               declare
                  From_E : constant Node_Id := Formal_By_Name (Formals, "from");
                  IE     : constant Node_Id := Formal_By_Name (Formals, "item");
                  LV     : constant Expr_Val := Emit_LValue (Ctx, IE);
                  LTI    : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                  Num_T  : constant Node_Id :=
                    (if Node_Valid (Get_Generic_Actual_Type (Subp_Decl, 1))
                     then Get_Generic_Actual_Type (Subp_Decl, 1)
                     else LV.Ada_Type);

                  function Get_IO_Fixed_Small_F64 (T : Node_Id) return IEEE_Float_64 is
                     Cur : Node_Id := T;
                  begin
                     if not Node_Valid (T) then
                        return 1.0E-9;
                     end if;
                     if Ctx.Sem /= null and then Base_Type_Decl (T) = Ctx.Sem.Std.Duration_Decl then
                        return 1.0E-9;
                     end if;
                     for Step in 1 .. 16 loop
                        exit when not Node_Valid (Cur);
                        if Ctx.Sem /= null and then Has_Sem (Cur) then
                           declare
                              SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Cur);
                           begin
                              if SI.Has_Small then
                                 return A95_Univ.To_F64 (SI.Small_Val);
                              elsif SI.Has_Delta then
                                 return A95_Univ.To_F64 (SI.Delta_Val);
                              end if;
                           end;
                        end if;
                        declare
                           FT  : constant Node_Id  := Full_Type_Decl (Cur);
                           CR  : constant Node_Rec := Get_Node (Cur);
                           FR  : constant Node_Rec := (if Node_Valid (FT) then Get_Node (FT) else CR);
                           Nxt : Node_Id := Nil_Node_Id;
                        begin
                           if Ctx.Sem /= null and then Node_Valid (FT) and then FT /= Cur and then Has_Sem (FT) then
                              declare
                                 SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, FT);
                              begin
                                 if SI.Has_Small then
                                    return A95_Univ.To_F64 (SI.Small_Val);
                                 elsif SI.Has_Delta then
                                    return A95_Univ.To_F64 (SI.Delta_Val);
                                 end if;
                              end;
                           end if;
                           if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication then
                              Nxt := Resolve_Type_Mark (CR.C1);
                           elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                             and then Node_Valid (CR.C2)
                           then
                              Nxt := Resolve_Type_Mark (CR.C2);
                           elsif Node_Valid (FR.C2)
                             and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                             and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                             and then Node_Valid (Get_Node (FR.C2).C1)
                           then
                              Nxt := Resolve_Type_Mark (Get_Node (FR.C2).C1);
                           elsif Node_Valid (FT) and then Base_Type_Decl (FT) /= Cur and then Base_Type_Decl (FT) /= FT then
                              Nxt := Base_Type_Decl (FT);
                           end if;
                           exit when not Node_Valid (Nxt) or else Nxt = Cur;
                           Cur := Nxt;
                        end;
                     end loop;
                     return 1.0E-9;
                  end Get_IO_Fixed_Small_F64;

                  -- RM 14.3.7(9) / 14.3.8(10) / 14.3.9(10): Out-of-range input raises DATA_ERROR!
                  procedure Emit_IO_Range_Check_Data_Error
                    (Val_Reg  : String;
                     Val_Pir  : String;
                     Sub_Type : Node_Id)
                  is
                     TI  : Type_Info;
                     BTy : Unbounded_String;
                     Lo  : Unbounded_String;
                     Hi  : Unbounded_String;
                  begin
                     if not Node_Valid (Sub_Type) or else Pir_Emit.Is_Terminated (Ctx.E) then
                        return;
                     end if;
                     TI := Get_Type_Info (Ctx, Sub_Type);
                     if TI.Kind /= TK_Scalar or else Val_Pir = "ptr" then
                        return;
                     end if;
                     Emit_Type_Bounds (Ctx, Sub_Type, BTy, Lo, Hi);
                     if Length (Lo) = 0 or else Length (Hi) = 0 then
                        return;
                     end if;
                     declare
                        BT  : constant String := To_String (BTy);
                        C1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dio_l");
                        C2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dio_h");
                        Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "dio_b");
                     begin
                        if TI.Is_Float then
                           declare
                              V : Unbounded_String := To_Unbounded_String (Val_Reg);
                           begin
                              if Val_Pir /= BT then
                                 declare
                                    CV : constant String := Pir_Emit.Next_Reg (Ctx.E, "dio_f");
                                 begin
                                    if BT = "f64" then
                                       Pir_Emit.Emit_Inst (Ctx.E, CV & " = fpext.f64 " & Val_Reg);
                                    else
                                       Pir_Emit.Emit_Inst (Ctx.E, CV & " = fptrunc.f32 " & Val_Reg);
                                    end if;
                                    V := To_Unbounded_String (CV);
                                 end;
                              end if;
                              Pir_Emit.Emit_Inst (Ctx.E, C1 & " = fcmp_ult." & BT & " " & To_String (V) & ", " & To_String (Lo));
                              Pir_Emit.Emit_Inst (Ctx.E, C2 & " = fcmp_ugt." & BT & " " & To_String (V) & ", " & To_String (Hi));
                           end;
                        else
                           declare
                              W_V : constant Natural := Int_Bits_Of_Pir (Val_Pir);
                              W_B : constant Natural := Int_Bits_Of_Pir (BT);
                              CTy : constant String := (if W_V >= W_B then Val_Pir else BT);
                              V_C : constant String := Emit_Int_Convert (Ctx, Val_Reg, Val_Pir, CTy, TI.Is_Unsigned);
                              L_C : constant String := Emit_Int_Convert (Ctx, To_String (Lo), BT, CTy, TI.Is_Unsigned);
                              H_C : constant String := Emit_Int_Convert (Ctx, To_String (Hi), BT, CTy, TI.Is_Unsigned);
                           begin
                              if TI.Is_Unsigned then
                                 Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_u." & CTy & " " & V_C & ", " & L_C);
                                 Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_gt_u." & CTy & " " & V_C & ", " & H_C);
                              else
                                 Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_s." & CTy & " " & V_C & ", " & L_C);
                                 Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_gt_s." & CTy & " " & V_C & ", " & H_C);
                              end if;
                           end;
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & C1 & ", " & C2);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_data_error");
                     end;
                  end Emit_IO_Range_Check_Data_Error;

                  procedure Emit_IO_Store_Item (Val_Reg : String) is
                  begin
                     Emit_Store_Scalar_To_LValue
                       (Ctx           => Ctx,
                        Dst_Addr      => To_String (LV.Reg),
                        Dst_Pir       => To_String (LTI.Pir_Type),
                        Dst_Aln       => Natural'Max (1, Natural'Min (Natural'Max (1, LV.Align), Natural'Max (1, LTI.Align))),
                        Val_Reg       => Val_Reg,
                        Is_Bitfield   => LV.Is_Bitfield,
                        Bit_Off       => LV.Bit_Off,
                        Bit_Size      => LV.Bit_Size,
                        Span_Bytes    => LV.Field_Span_Bytes,
                        Is_Bit_Packed => LV.Is_Bit_Packed,
                        Bit_Idx_Reg   => To_String (LV.Bit_Idx_Reg));
                  end Emit_IO_Store_Item;

                  procedure Emit_IO_Store_Real_F64 (RF_Reg : String) is
                  begin
                     if Is_Fix or else LTI.Is_Fixed then
                        declare
                           Inv  : constant IEEE_Float_64 := 1.0 / Get_IO_Fixed_Small_F64 (LV.Ada_Type);
                           IC   : constant String := Emit_Float_Const (Ctx, Inv, "f64", "ism");
                           Sc   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsc");
                           MinF : constant String := Emit_Float_Const (Ctx, -9.223372036854775E+18, "f64", "dlo");
                           MaxF : constant String := Emit_Float_Const (Ctx,  9.223372036854775E+18, "f64", "dhi");
                           CLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dcl");
                           CHi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dch");
                           Ovf  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dcb");
                           LoC  : constant String := Emit_Int_Const (Ctx, Integer_64'First, "i64", "lo");
                           HiC  : constant String := Emit_Int_Const (Ctx, Integer_64'Last, "i64", "hi");
                           NoCk : constant String := Emit_Int_Const (Ctx, 0, "i32", "ck");
                           R64  : Unbounded_String;
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & RF_Reg & ", " & IC);
                           Pir_Emit.Emit_Inst (Ctx.E, CLo & " = fcmp_ult.f64 " & Sc & ", " & MinF);
                           Pir_Emit.Emit_Inst (Ctx.E, CHi & " = fcmp_uge.f64 " & Sc & ", " & MaxF);
                           Pir_Emit.Emit_Inst (Ctx.E, Ovf & " = or.i8 " & CLo & ", " & CHi);
                           Emit_Check_Fail_If (Ctx, Ovf, "@__ada_exc_data_error");
                           Emit_Call_Or_Invoke
                             (Ctx      => Ctx,
                              Func_Sym => "@__ada_f64_to_i64_round",
                              Args_Str => Sc & ", " & LoC & ", " & HiC & ", " & NoCk,
                              Ret_Type => "i64",
                              Res_Reg  => R64);
                           Emit_IO_Range_Check_Data_Error (To_String (R64), "i64", Num_T);
                           if LV.Ada_Type /= Num_T then
                              Emit_Range_Check (Ctx, To_String (R64), "i64", LV.Ada_Type);
                           end if;
                           Emit_IO_Store_Item (Emit_Int_Convert (Ctx, To_String (R64), "i64", To_String (LTI.Pir_Type), False));
                        end;
                     else
                        Emit_IO_Range_Check_Data_Error (RF_Reg, "f64", Num_T);
                        declare
                           Out_V : constant String := Emit_Typed_Scalar_Convert
                             (Ctx, RF_Reg,
                              (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id), "f64",
                              LV.Ada_Type, To_String (LTI.Pir_Type), Check_Range => (LV.Ada_Type /= Num_T));
                        begin
                           Emit_IO_Store_Item (Out_V);
                        end;
                     end if;
                  end Emit_IO_Store_Real_F64;
               begin
                  if Node_Valid (From_E) then
                     -- String overload: Get (From : in String; Item : out Num/Enum; Last : out Positive)
                     declare
                        FV    : constant Expr_Val := Emit_Expr (Ctx, From_E);
                        LLV   : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "last"));
                        F64   : Unbounded_String;
                        Hi64  : Unbounded_String;
                        LTmp  : constant String := Pir_Emit.Next_Reg (Ctx.E, "glt");
                     begin
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, FV, 1, F64, Hi64);
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, LTmp & " = alloca i32, align 4");
                        declare
                           FLen64 : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (Hi64));
                           FLen32 : constant String := Emit_Int_Convert (Ctx, FLen64, "i64", "i32", False);
                        begin
                           if Is_Flt then
                              declare
                                 RF : Unbounded_String;
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_float_str", To_String (FV.Reg) & ", " & FLen32 & ", " & LTmp, "f64", RF);
                                 Emit_IO_Store_Real_F64 (To_String (RF));
                              end;
                           elsif Is_Enum then
                              declare
                                 Cnt  : Natural := 0;
                                 Tbl  : constant String := Ensure_Enum_Image_Table (Ctx, LV.Ada_Type, Cnt);
                                 SkLp : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_sk");
                                 SkBd : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_sb");
                                 SkDn : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_sd");
                                 ChQ  : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_q");
                                 IdLp : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_il");
                                 IdBd : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_ib");
                                 Done : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_dn");
                                 I0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egi0");
                                 C0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egc0");
                                 P0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egp0");
                                 B0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egb0");
                                 Sp0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egs0");
                                 Tb0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egt0");
                                 Ws0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egw0");
                                 N0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egn0");
                                 St   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egst");
                                 Emp  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egem");
                                 PSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egps");
                                 BSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egbs");
                                 IsQ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq");
                                 QEnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "egqe");
                                 I1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egi1");
                                 C1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egc1");
                                 P1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egp1");
                                 B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egb1");
                                 A1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ega1");
                                 A2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ega2");
                                 Up   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egup");
                                 Lo1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egl1");
                                 Lo2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egl2");
                                 Lo   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eglo");
                                 D1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egd1");
                                 D2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egd2");
                                 Dg   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egdg");
                                 Us   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egus");
                                 O1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego1");
                                 O2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego2");
                                 IdC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egic");
                                 N1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egn1");
                                 EndI : constant String := Pir_Emit.Next_Reg (Ctx.E, "egen");
                                 TL64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "egtl");
                                 TL32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "egt3");
                                 E32  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ege3");
                                 TA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egta");
                                 Pos  : Unbounded_String;
                              begin
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & SkLp & "(0)");
                                 Pir_Emit.Emit_Label (Ctx.E, SkLp, I0 & ": i64");
                                 Pir_Emit.Emit_Inst (Ctx.E, C0 & " = cmp_lt_s.i64 " & I0 & ", " & FLen64);
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & C0 & ", " & SkBd & ", " & SkDn & "(" & I0 & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, SkBd);
                                 Pir_Emit.Emit_Inst (Ctx.E, P0 & " = ptr_add.i64 " & To_String (FV.Reg) & ", " & I0);
                                 Pir_Emit.Emit_Inst (Ctx.E, B0 & " = load.i8 " & P0 & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Sp0 & " = cmp_eq.i8 " & B0 & ", 32");
                                 Pir_Emit.Emit_Inst (Ctx.E, Tb0 & " = cmp_eq.i8 " & B0 & ", 9");
                                 Pir_Emit.Emit_Inst (Ctx.E, Ws0 & " = or.i8 " & Sp0 & ", " & Tb0);
                                 Pir_Emit.Emit_Inst (Ctx.E, N0 & " = add.i64 " & I0 & ", 1");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & Ws0 & ", " & SkLp & "(" & N0 & "), " & SkDn & "(" & I0 & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, SkDn, St & ": i64");
                                 Pir_Emit.Emit_Inst (Ctx.E, Emp & " = cmp_ge_s.i64 " & St & ", " & FLen64);
                                 Emit_Check_Fail_If (Ctx, Emp, "@__ada_exc_data_error");
                                 Pir_Emit.Emit_Inst (Ctx.E, PSt & " = ptr_add.i64 " & To_String (FV.Reg) & ", " & St);
                                 Pir_Emit.Emit_Inst (Ctx.E, BSt & " = load.i8 " & PSt & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, IsQ & " = cmp_eq.i8 " & BSt & ", 39");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & IsQ & ", " & ChQ & ", " & IdLp & "(" & St & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, ChQ);
                                 Pir_Emit.Emit_Inst (Ctx.E, QEnd & " = add.i64 " & St & ", 3");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & QEnd & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, IdLp, I1 & ": i64");
                                 Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & I1 & ", " & FLen64);
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & C1 & ", " & IdBd & ", " & Done & "(" & I1 & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, IdBd);
                                 Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & To_String (FV.Reg) & ", " & I1);
                                 Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load.i8 " & P1 & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, A1 & " = cmp_ge_u.i8 " & B1 & ", 65");
                                 Pir_Emit.Emit_Inst (Ctx.E, A2 & " = cmp_le_u.i8 " & B1 & ", 90");
                                 Pir_Emit.Emit_Inst (Ctx.E, Up & " = and.i8 " & A1 & ", " & A2);
                                 Pir_Emit.Emit_Inst (Ctx.E, Lo1 & " = cmp_ge_u.i8 " & B1 & ", 97");
                                 Pir_Emit.Emit_Inst (Ctx.E, Lo2 & " = cmp_le_u.i8 " & B1 & ", 122");
                                 Pir_Emit.Emit_Inst (Ctx.E, Lo & " = and.i8 " & Lo1 & ", " & Lo2);
                                 Pir_Emit.Emit_Inst (Ctx.E, D1 & " = cmp_ge_u.i8 " & B1 & ", 48");
                                 Pir_Emit.Emit_Inst (Ctx.E, D2 & " = cmp_le_u.i8 " & B1 & ", 57");
                                 Pir_Emit.Emit_Inst (Ctx.E, Dg & " = and.i8 " & D1 & ", " & D2);
                                 Pir_Emit.Emit_Inst (Ctx.E, Us & " = cmp_eq.i8 " & B1 & ", 95");
                                 Pir_Emit.Emit_Inst (Ctx.E, O1 & " = or.i8 " & Up & ", " & Lo);
                                 Pir_Emit.Emit_Inst (Ctx.E, O2 & " = or.i8 " & Dg & ", " & Us);
                                 Pir_Emit.Emit_Inst (Ctx.E, IdC & " = or.i8 " & O1 & ", " & O2);
                                 Pir_Emit.Emit_Inst (Ctx.E, N1 & " = add.i64 " & I1 & ", 1");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & IdC & ", " & IdLp & "(" & N1 & "), " & Done & "(" & I1 & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, Done, EndI & ": i64");
                                 Pir_Emit.Emit_Inst (Ctx.E, TL64 & " = sub.i64 " & EndI & ", " & St);
                                 Pir_Emit.Emit_Inst (Ctx.E, TL32 & " = trunc.i32 " & TL64);
                                 Pir_Emit.Emit_Inst (Ctx.E, E32  & " = trunc.i32 " & EndI);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & E32 & ", " & LTmp & ", align 4");
                                 Pir_Emit.Emit_Inst (Ctx.E, TA & " = addr " & Tbl);
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_val_enum", PSt & ", " & TL32 & ", " & TA & ", " & Pir_Emit.Img (Cnt), "i32", Pos);
                                 declare
                                    Rep     : constant String := Emit_Enum_Pos_To_Rep (Ctx, To_String (Pos), "i32", LV.Ada_Type);
                                    Rep_Pir : constant String := (if Length (LTI.Pir_Type) > 0 then To_String (LTI.Pir_Type) else "i32");
                                    Out_V   : constant String := Emit_Int_Convert (Ctx, Rep, Rep_Pir, To_String (LTI.Pir_Type), LTI.Is_Unsigned);
                                 begin
                                    Emit_IO_Range_Check_Data_Error (Out_V, To_String (LTI.Pir_Type), Num_T);
                                    if LV.Ada_Type /= Num_T then
                                       Emit_Range_Check (Ctx, Out_V, To_String (LTI.Pir_Type), LV.Ada_Type);
                                    end if;
                                    Emit_IO_Store_Item (Out_V);
                                 end;
                              end;
                           else
                              declare
                                 RI : Unbounded_String;
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_int_str", To_String (FV.Reg) & ", " & FLen32 & ", " & LTmp, "i64", RI);
                                 Emit_IO_Range_Check_Data_Error (To_String (RI), "i64", Num_T);
                                 if LV.Ada_Type /= Num_T then
                                    Emit_Range_Check (Ctx, To_String (RI), "i64", LV.Ada_Type);
                                 end if;
                                 Emit_IO_Store_Item (Emit_Int_Convert (Ctx, To_String (RI), "i64", To_String (LTI.Pir_Type), Is_Mod));
                              end;
                           end if;
                        end;
                        -- Store Last := From'First + Consumed - 1
                        declare
                           C32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "glc");
                           A64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "gla");
                           L64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "gll");
                           LST : constant Type_Info := Get_Type_Info (Ctx, LLV.Ada_Type);
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, C32 & " = load.i32 " & LTmp & ", align 4");
                           declare
                              C64 : constant String := Emit_Widen_To_I64 (Ctx, C32, "i32", False);
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, A64 & " = add.i64 " & To_String (F64) & ", " & C64);
                              Pir_Emit.Emit_Inst (Ctx.E, L64 & " = sub.i64 " & A64 & ", 1");
                           end;
                           declare
                              LO : constant String := Emit_Int_Convert (Ctx, L64, "i64", To_String (LST.Pir_Type), False);
                           begin
                              Pir_Emit.Emit_Inst
                                (Ctx.E, "store." & To_String (LST.Pir_Type) & " " & LO
                                 & ", " & To_String (LLV.Reg) & ", align " & Pir_Emit.Img (LST.Align));
                           end;
                        end;
                        return Res;
                     end;
                  end if;

                  -- File overload: Get ([File,] Item [, Width])
                  declare
                     F_Reg : constant String := Eval_File_Or_Default (True);
                     WE    : constant Node_Id := Formal_By_Name (Formals, "width");
                     W32   : Unbounded_String := To_Unbounded_String ("0");
                  begin
                     if Node_Valid (WE) then
                        declare
                           WV : constant Expr_Val := Emit_Expr (Ctx, WE);
                        begin
                           W32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (WV.Reg), To_String (WV.Pir_Type), "i32", False));
                        end;
                     end if;
                     if Is_Flt then
                        declare
                           RF : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_float", F_Reg & ", " & To_String (W32), "f64", RF);
                           Emit_IO_Store_Real_F64 (To_String (RF));
                        end;
                     elsif Is_Enum then
                        -- Read next enum token from file into 128-byte buffer and call @__ada_val_enum
                        declare
                           Cnt  : Natural := 0;
                           Tbl  : constant String := Ensure_Enum_Image_Table (Ctx, LV.Ada_Type, Cnt);
                           Buf  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egb");
                           SkLp : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_sk");
                           GotC : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_gc");
                           RdQ  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_rq");
                           RdLp : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_rl");
                           Done : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_dn");
                           C32  : Unbounded_String;
                           Sp   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egs");
                           Tb   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egt");
                           Nl   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egn");
                           Cr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egr");
                           W1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egw1");
                           W2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egw2");
                           Ws   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egws");
                           Ch0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egc0");
                           IsQ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq");
                           C1   : Unbounded_String;
                           C2   : Unbounded_String;
                           B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq1");
                           B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq2");
                           P1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egp1");
                           P2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egp2");
                           LenI : constant String := Pir_Emit.Next_Reg (Ctx.E, "egln");
                           Cn   : Unbounded_String;
                           Bn   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egbn");
                           A1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ega1");
                           A2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ega2");
                           Up   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egup");
                           Lo1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egl1");
                           Lo2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egl2");
                           Lo   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eglo");
                           D1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egd1");
                           D2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egd2");
                           Dg   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egdg");
                           Us   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egus");
                           O1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego1");
                           O2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego2");
                           IdC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egic");
                           SpOk : constant String := Pir_Emit.Next_Reg (Ctx.E, "egso");
                           Keep : constant String := Pir_Emit.Next_Reg (Ctx.E, "egkp");
                           WrB  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_wb");
                           EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egep");
                           Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egnx");
                           FLen : constant String := Pir_Emit.Next_Reg (Ctx.E, "egfl");
                           FL32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "egf3");
                           TA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egta");
                           Pos  : Unbounded_String;
                        begin
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [128 x i8], align 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & SkLp);
                           Pir_Emit.Emit_Label (Ctx.E, SkLp);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", C32);
                           Pir_Emit.Emit_Inst (Ctx.E, Sp & " = cmp_eq.i32 " & To_String (C32) & ", 32");
                           Pir_Emit.Emit_Inst (Ctx.E, Tb & " = cmp_eq.i32 " & To_String (C32) & ", 9");
                           Pir_Emit.Emit_Inst (Ctx.E, Nl & " = cmp_eq.i32 " & To_String (C32) & ", 10");
                           Pir_Emit.Emit_Inst (Ctx.E, Cr & " = cmp_eq.i32 " & To_String (C32) & ", 13");
                           Pir_Emit.Emit_Inst (Ctx.E, W1 & " = or.i8 " & Sp & ", " & Tb);
                           Pir_Emit.Emit_Inst (Ctx.E, W2 & " = or.i8 " & Nl & ", " & Cr);
                           Pir_Emit.Emit_Inst (Ctx.E, Ws & " = or.i8 " & W1 & ", " & W2);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Ws & ", " & SkLp & ", " & GotC);
                           Pir_Emit.Emit_Label (Ctx.E, GotC);
                           Pir_Emit.Emit_Inst (Ctx.E, Ch0 & " = trunc.i8 " & To_String (C32));
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Ch0 & ", " & Buf & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, IsQ & " = cmp_eq.i8 " & Ch0 & ", 39");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & IsQ & ", " & RdQ & ", " & RdLp & "(1)");
                           Pir_Emit.Emit_Label (Ctx.E, RdQ);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", C1);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", C2);
                           Pir_Emit.Emit_Inst (Ctx.E, B1 & " = trunc.i8 " & To_String (C1));
                           Pir_Emit.Emit_Inst (Ctx.E, B2 & " = trunc.i8 " & To_String (C2));
                           Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & Buf & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, P2 & " = ptr_add.i64 " & Buf & ", 2");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & B1 & ", " & P1 & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & B2 & ", " & P2 & ", align 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(3)");
                           Pir_Emit.Emit_Label (Ctx.E, RdLp, LenI & ": i64");
                           declare
                              EolR : Unbounded_String;
                              IsEol : constant String := Pir_Emit.Next_Reg (Ctx.E, "egeol");
                              ContL : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_ct");
                           begin
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_eol", F_Reg, "i32", EolR);
                              Pir_Emit.Emit_Inst (Ctx.E, IsEol & " = cmp_ne.i32 " & To_String (EolR) & ", 0");
                              Pir_Emit.Emit_Term (Ctx.E, "br " & IsEol & ", " & Done & "(" & LenI & "), " & ContL);
                              Pir_Emit.Emit_Label (Ctx.E, ContL);
                           end;
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", Cn);
                           Pir_Emit.Emit_Inst (Ctx.E, Bn & " = trunc.i8 " & To_String (Cn));
                           Pir_Emit.Emit_Inst (Ctx.E, A1 & " = cmp_ge_u.i8 " & Bn & ", 65");
                           Pir_Emit.Emit_Inst (Ctx.E, A2 & " = cmp_le_u.i8 " & Bn & ", 90");
                           Pir_Emit.Emit_Inst (Ctx.E, Up & " = and.i8 " & A1 & ", " & A2);
                           Pir_Emit.Emit_Inst (Ctx.E, Lo1 & " = cmp_ge_u.i8 " & Bn & ", 97");
                           Pir_Emit.Emit_Inst (Ctx.E, Lo2 & " = cmp_le_u.i8 " & Bn & ", 122");
                           Pir_Emit.Emit_Inst (Ctx.E, Lo & " = and.i8 " & Lo1 & ", " & Lo2);
                           Pir_Emit.Emit_Inst (Ctx.E, D1 & " = cmp_ge_u.i8 " & Bn & ", 48");
                           Pir_Emit.Emit_Inst (Ctx.E, D2 & " = cmp_le_u.i8 " & Bn & ", 57");
                           Pir_Emit.Emit_Inst (Ctx.E, Dg & " = and.i8 " & D1 & ", " & D2);
                           Pir_Emit.Emit_Inst (Ctx.E, Us & " = cmp_eq.i8 " & Bn & ", 95");
                           Pir_Emit.Emit_Inst (Ctx.E, O1 & " = or.i8 " & Up & ", " & Lo);
                           Pir_Emit.Emit_Inst (Ctx.E, O2 & " = or.i8 " & Dg & ", " & Us);
                           Pir_Emit.Emit_Inst (Ctx.E, IdC & " = or.i8 " & O1 & ", " & O2);
                           Pir_Emit.Emit_Inst (Ctx.E, SpOk & " = cmp_lt_s.i64 " & LenI & ", 127");
                           Pir_Emit.Emit_Inst (Ctx.E, Keep & " = and.i8 " & IdC & ", " & SpOk);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Keep & ", " & WrB & ", " & Done & "(" & LenI & ")");
                           Pir_Emit.Emit_Label (Ctx.E, WrB);
                           Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & Buf & ", " & LenI);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Bn & ", " & EP & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & LenI & ", 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & RdLp & "(" & Nxt & ")");
                           Pir_Emit.Emit_Label (Ctx.E, Done, FLen & ": i64");
                           Pir_Emit.Emit_Inst (Ctx.E, FL32 & " = trunc.i32 " & FLen);
                           Pir_Emit.Emit_Inst (Ctx.E, TA & " = addr " & Tbl);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_val_enum", Buf & ", " & FL32 & ", " & TA & ", " & Pir_Emit.Img (Cnt), "i32", Pos);
                           declare
                              Rep     : constant String := Emit_Enum_Pos_To_Rep (Ctx, To_String (Pos), "i32", LV.Ada_Type);
                              Rep_Pir : constant String := (if Length (LTI.Pir_Type) > 0 then To_String (LTI.Pir_Type) else "i32");
                              Out_V   : constant String := Emit_Int_Convert (Ctx, Rep, Rep_Pir, To_String (LTI.Pir_Type), LTI.Is_Unsigned);
                           begin
                              Emit_IO_Range_Check_Data_Error (Out_V, To_String (LTI.Pir_Type), Num_T);
                              if LV.Ada_Type /= Num_T then
                                 Emit_Range_Check (Ctx, Out_V, To_String (LTI.Pir_Type), LV.Ada_Type);
                              end if;
                              Emit_IO_Store_Item (Out_V);
                           end;
                        end;
                     else
                        declare
                           RI : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_int", F_Reg & ", " & To_String (W32), "i64", RI);
                           Emit_IO_Range_Check_Data_Error (To_String (RI), "i64", Num_T);
                           if LV.Ada_Type /= Num_T then
                              Emit_Range_Check (Ctx, To_String (RI), "i64", LV.Ada_Type);
                           end if;
                           Emit_IO_Store_Item (Emit_Int_Convert (Ctx, To_String (RI), "i64", To_String (LTI.Pir_Type), Is_Mod));
                        end;
                     end if;
                  end;
                  return Res;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 6. Ada.Sequential_IO / Ada.Direct_IO
      -- =====================================================================
      if Pkg_Path = "ada.sequential_io" or else Pkg_Path = "sequential_io"
        or else Pkg_Path = "ada.direct_io" or else Pkg_Path = "direct_io"
      then
         declare
            Elem_T  : constant Node_Id := Get_Generic_Actual_Type (Subp_Decl, 1);
            Elem_Sz : constant Natural := Natural'Max (1, Elem_Storage_Size (Get_Type_Info (Ctx, Elem_T)));
            Dummy   : Unbounded_String;
         begin
            if Subp_Low = "create" or else Subp_Low = "open" then
               Handled := True;
               declare
                  FE   : constant Node_Id := Formal_By_Name (Formals, "file");
                  ME   : constant Node_Id := Formal_By_Name (Formals, "mode");
                  NE   : constant Node_Id := Formal_By_Name (Formals, "name");
                  FLV  : constant Expr_Val := Emit_LValue (Ctx, FE);
                  M32  : constant String :=
                    (if Node_Valid (ME) then Emit_Int_Convert (Ctx, To_String (Emit_Expr (Ctx, ME).Reg), To_String (Emit_Expr (Ctx, ME).Pir_Type), "i32", True) else "1");
                  NP   : Unbounded_String := To_Unbounded_String ("null");
                  NL32 : Unbounded_String := To_Unbounded_String ("0");
                  Fn   : constant String := (if Subp_Low = "create" then "@__ada_bio_create" else "@__ada_bio_open");
                  FH   : Unbounded_String;
               begin
                  if Node_Valid (NE) then
                     declare
                        NV   : constant Expr_Val := Emit_Expr (Ctx, NE);
                        NL64 : Unbounded_String;
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NV, NP, NL64);
                        NL32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (NL64), "i64", "i32", False));
                     end;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, Fn, M32 & ", " & To_String (NP) & ", " & To_String (NL32) & ", " & Pir_Emit.Img (Elem_Sz), "i64", FH);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (FH) & ", " & To_String (FLV.Reg) & ", align 8");
                  return Res;
               end;
            elsif Subp_Low = "close" or else Subp_Low = "delete" then
               Handled := True;
               declare
                  FLV : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "file"));
                  FH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bf");
                  Fn  : constant String := (if Subp_Low = "close" then "@__ada_bio_close" else "@__ada_bio_delete");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  Emit_Call_Or_Invoke (Ctx, Fn, FH, "void", Dummy);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & To_String (FLV.Reg) & ", align 8");
                  return Res;
               end;
            elsif Subp_Low = "reset" then
               Handled := True;
               declare
                  FE  : constant Node_Id := Formal_By_Name (Formals, "file");
                  ME  : constant Node_Id := Formal_By_Name (Formals, "mode");
                  FLV : constant Expr_Val := Emit_LValue (Ctx, FE);
                  FH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bf");
                  M32 : Unbounded_String := To_Unbounded_String ("-1");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  if Node_Valid (ME) then
                     declare
                        MV : constant Expr_Val := Emit_Expr (Ctx, ME);
                     begin
                        M32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", True));
                     end;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_reset", FH & ", " & To_String (M32), "void", Dummy);
                  return Res;
               end;
            elsif Subp_Low = "is_open" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  R32  : Unbounded_String;
                  B    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bio");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_is_open", To_String (FH_V.Reg), "i32", R32, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, B & " = cmp_ne.i32 " & To_String (R32) & ", 0");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (B);
                  return Res;
               end;
            elsif Subp_Low = "mode" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  R32  : Unbounded_String;
                  RTI  : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_mode", To_String (FH_V.Reg), "i32", R32);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := RTI.Pir_Type; Res.Align := RTI.Align;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R32), "i32", To_String (RTI.Pir_Type), True));
                  return Res;
               end;
            elsif Subp_Low = "name" or else Subp_Low = "form" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  Fn   : constant String := (if Subp_Low = "name" then "@__ada_bio_name" else "@__ada_bio_form");
                  CS   : Unbounded_String;
                  Len  : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, To_String (FH_V.Reg), "ptr", CS);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", To_String (CS), "i32", Len, Nounwind => True);
                  return Make_Str_Slice (Ctx, To_String (CS), To_String (Len));
               end;
            elsif Subp_Low = "read" or else Subp_Low = "write" then
               Handled := True;
               declare
                  FH_V  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  IE    : constant Node_Id := Formal_By_Name (Formals, "item");
                  At_E  : constant Node_Id := (if Subp_Low = "read" then Formal_By_Name (Formals, "from") else Formal_By_Name (Formals, "to"));
                  Idx64 : Unbounded_String := To_Unbounded_String ("0");
                  Ptr_R : Unbounded_String;
                  ISz   : Natural := Elem_Sz;
               begin
                  if Node_Valid (At_E) then
                     declare
                        AV : constant Expr_Val := Emit_Expr (Ctx, At_E);
                     begin
                        Idx64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False));
                     end;
                  end if;
                  if Subp_Low = "read" then
                     declare
                        Inner_IE   : Node_Id := IE;
                        Conv_Chain : Node_Vecs.Vector;
                        Elem_TI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                     begin
                        Peel_View_Conversions (IE, Inner_IE, Conv_Chain);
                        if not Conv_Chain.Is_Empty or else Elem_TI.Kind = TK_Record then
                           declare
                              LV     : constant Expr_Val := Emit_LValue (Ctx, Inner_IE);
                              Tmp_R  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sior");
                              E_Aln  : constant Natural  := Natural'Max (1, Elem_Storage_Align (Elem_TI));
                              Src_EV : Expr_Val;
                              Dst_C  : Boolean := not Is_Unconstrained (LV.Ada_Type);
                           begin
                              Pir_Emit.Emit_Entry_Alloca
                                (Ctx.E, Tmp_R & " = alloca.ptr " & Pir_Emit.Img (Elem_Sz) & ", align " & Pir_Emit.Img (E_Aln));
                              Emit_Call_Or_Invoke
                                (Ctx, "@__ada_bio_read",
                                 To_String (FH_V.Reg) & ", " & Tmp_R & ", " & Pir_Emit.Img (Elem_Sz) & ", " & To_String (Idx64),
                                 "void", Dummy);

                              -- RM 14.2.2(21): If Element_Type is a constrained record subtype,
                              -- check read discriminants against Element_Type's constraint -> DATA_ERROR!
                              if Elem_TI.Kind = TK_Record and then Node_Valid (Elem_T) then
                                 declare
                                    Sub_DC : Node_Id := Nil_Node_Id;
                                    ER     : constant Node_Rec := Get_Node (Elem_T);
                                 begin
                                    if ER.Elem_Kind = A_Declaration and then ER.Decl_Kind = A_Subtype_Declaration
                                      and then Node_Valid (ER.C2)
                                      and then Get_Node (ER.C2).Def_Kind = A_Subtype_Indication
                                      and then Node_Valid (Get_Node (ER.C2).C2)
                                      and then Get_Node (Get_Node (ER.C2).C2).Constraint_Kind = Asis.A_Discriminant_Constraint
                                    then
                                       Sub_DC := Get_Node (ER.C2).C2;
                                    elsif ER.Elem_Kind = A_Definition and then ER.Def_Kind = A_Subtype_Indication
                                      and then Node_Valid (ER.C2)
                                      and then Get_Node (ER.C2).Constraint_Kind = Asis.A_Discriminant_Constraint
                                    then
                                       Sub_DC := ER.C2;
                                    end if;
                                    if Node_Valid (Sub_DC) then
                                       declare
                                          Full_R     : constant Node_Id := Full_Type_Decl (Elem_T);
                                          Disc_Defs  : Node_Vecs.Vector;
                                          Disc_Types : Node_Vecs.Vector;
                                          Probe_R    : Node_Id := Full_R;
                                          DCR        : constant Node_Rec := Get_Node (Sub_DC);
                                       begin
                                          for Step in 1 .. 16 loop
                                             exit when not Node_Valid (Probe_R);
                                             declare
                                                PR : constant Node_Rec := Get_Node (Probe_R);
                                             begin
                                                if Node_Valid (PR.C1) and then Get_Node (PR.C1).Def_Kind = A_Known_Discriminant_Part then
                                                   for DI in 1 .. List_Length (Get_Node (PR.C1).L1) loop
                                                      declare
                                                         DS : constant Node_Id  := List_Item (Get_Node (PR.C1).L1, DI);
                                                         DR : constant Node_Rec := Get_Node (DS);
                                                         DT : constant Node_Id  := Resolve_Type_Mark (DR.C1);
                                                      begin
                                                         for NI in 1 .. List_Length (DR.L1) loop
                                                            Disc_Defs.Append (List_Item (DR.L1, NI));
                                                            Disc_Types.Append (DT);
                                                         end loop;
                                                      end;
                                                   end loop;
                                                   exit;
                                                elsif Node_Valid (PR.C2)
                                                  and then Get_Node (PR.C2).Def_Kind = A_Type_Definition
                                                  and then Get_Node (PR.C2).Type_Kind in A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                                                  and then Node_Valid (Get_Node (PR.C2).C1)
                                                then
                                                   declare
                                                      PN : constant Node_Id := Full_Type_Decl (Resolve_Type_Mark (Get_Node (PR.C2).C1));
                                                   begin
                                                      exit when not Node_Valid (PN) or else PN = Probe_R;
                                                      Probe_R := PN;
                                                   end;
                                                else
                                                   exit;
                                                end if;
                                             end;
                                          end loop;

                                          for DK in 1 .. List_Length (DCR.L1) loop
                                             declare
                                                Assoc_N : constant Node_Id  := List_Item (DCR.L1, DK);
                                                AR      : constant Node_Rec := Get_Node (Assoc_N);
                                                Expr_N  : constant Node_Id  :=
                                                  (if AR.Elem_Kind = An_Association then AR.C2 else Assoc_N);
                                                D_Idx   : Natural := 0;
                                             begin
                                                if AR.Elem_Kind = An_Association and then Node_Valid (AR.C1) then
                                                   declare
                                                      Want : constant String := To_Lower (Name_Text (Get_Node (AR.C1).Name));
                                                   begin
                                                      for DI in 1 .. Natural (Disc_Defs.Length) loop
                                                         if To_Lower (Name_Text (Get_Node (Disc_Defs.Element (DI)).Name)) = Want then
                                                            D_Idx := DI;
                                                            exit;
                                                         end if;
                                                      end loop;
                                                   end;
                                                elsif DK <= Natural (Disc_Defs.Length) then
                                                   D_Idx := DK;
                                                end if;
                                                if D_Idx > 0 then
                                                   declare
                                                      D_Def  : constant Node_Id     := Disc_Defs.Element (D_Idx);
                                                      D_Type : constant Node_Id     := Disc_Types.Element (D_Idx);
                                                      FKey   : constant Unsigned_64 := Make_Pair_Key (Full_R, D_Def);
                                                   begin
                                                      if Ctx.Fields.Contains (FKey) then
                                                         declare
                                                            FE    : constant Field_Entry := Ctx.Fields.Element (FKey);
                                                            DTI   : constant Type_Info   := Get_Type_Info (Ctx, D_Type);
                                                            SP    : constant String      := Elem_Storage_Pir_Type (Ctx, DTI);
                                                            Aln   : constant Natural     := Natural'Max (1, Elem_Storage_Align (DTI));
                                                            FP    : Unbounded_String;
                                                            Raw   : constant String      := Pir_Emit.Next_Reg (Ctx.E, "siod");
                                                            Act64 : Unbounded_String;
                                                            EV    : constant Expr_Val    := Emit_Expr (Ctx, Expr_N, D_Type);
                                                            Exp64 : constant String      :=
                                                              Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), DTI.Is_Unsigned);
                                                            Neq   : constant String      := Pir_Emit.Next_Reg (Ctx.E, "sione");
                                                         begin
                                                            if FE.Byte_Offset = 0 then
                                                               FP := To_Unbounded_String (Tmp_R);
                                                            else
                                                               declare
                                                                  OffP : constant String := Pir_Emit.Next_Reg (Ctx.E, "siofp");
                                                               begin
                                                                  Pir_Emit.Emit_Inst (Ctx.E, OffP & " = ptr_add.i64 " & Tmp_R & ", " & Pir_Emit.Img (FE.Byte_Offset));
                                                                  FP := To_Unbounded_String (OffP);
                                                               end;
                                                            end if;
                                                            Pir_Emit.Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & To_String (FP) & ", align " & Pir_Emit.Img (Aln));
                                                            Act64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, SP, DTI.Is_Unsigned));
                                                            Pir_Emit.Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (Act64) & ", " & Exp64);
                                                            Emit_Check_Fail_If (Ctx, Neq, "@__ada_exc_data_error");
                                                         end;
                                                      end if;
                                                   end;
                                                end if;
                                             end;
                                          end loop;
                                       end;
                                    end if;
                                 end;
                              end if;

                              -- Determine whether Inner_IE is a constrained discriminated variable
                              if Node_Valid (Inner_IE) and then Get_Node (Inner_IE).Expr_Kind = An_Identifier then
                                 declare
                                    IDef : constant Node_Id :=
                                      (if Node_Valid (Get_Node (Inner_IE).Sem_Def)
                                       then Get_Node (Inner_IE).Sem_Def
                                       else Get_Node (Inner_IE).Sem_Decl);
                                 begin
                                    if Node_Valid (IDef) and then Ctx.Vars.Contains (IDef) then
                                       Dst_C := Ctx.Vars.Element (IDef).Is_Constrained;
                                    end if;
                                 end;
                              end if;

                              Src_EV.Kind     := EK_Addr;
                              Src_EV.Reg      := To_Unbounded_String (Tmp_R);
                              Src_EV.Ada_Type := Elem_T;
                              Src_EV.Pir_Type := Elem_TI.Pir_Type;
                              Src_EV.Align    := E_Aln;
                              A95_CG_Expr.Composite.Emit_Copy_Composite
                                (Ctx, To_String (LV.Reg), Src_EV, LV.Ada_Type,
                                 Is_Assign => True, Register_Fin => False, Dst_Constrained => Dst_C);
                           end;
                        else
                           declare
                              LV : constant Expr_Val := Emit_LValue (Ctx, IE);
                           begin
                              Ptr_R := LV.Reg;
                              ISz   := Natural'Max (1, Elem_Storage_Size (Get_Type_Info (Ctx, LV.Ada_Type)));
                           end;
                           Emit_Call_Or_Invoke
                             (Ctx, "@__ada_bio_read",
                              To_String (FH_V.Reg) & ", " & To_String (Ptr_R) & ", " & Pir_Emit.Img (ISz) & ", " & To_String (Idx64),
                              "void", Dummy);
                        end if;
                     end;
                  else
                     declare
                        IV  : constant Expr_Val := Emit_Expr (Ctx, IE, Elem_T);
                        ET  : constant Node_Id := (if Node_Valid (Elem_T) then Elem_T else IV.Ada_Type);
                        ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
                     begin
                        ISz := Natural'Max (1, Elem_Storage_Size (ETI));
                        if IV.Kind = EK_Scalar then
                           declare
                              PTy : constant String :=
                                (if Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type)
                                 else To_String (IV.Pir_Type));
                              Aln : constant Natural := Natural'Max (1, ETI.Align);
                              Val : constant String :=
                                Emit_Typed_Scalar_Convert
                                  (Ctx, To_String (IV.Reg), IV.Ada_Type, To_String (IV.Pir_Type),
                                   ET, PTy, Check_Range => Ctx.Enable_Checks);
                              Tmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "bw");
                           begin
                              Pir_Emit.Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & PTy & ", align " & Pir_Emit.Img (Aln));
                              Pir_Emit.Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & Tmp & ", align " & Pir_Emit.Img (Aln));
                              Ptr_R := To_Unbounded_String (Tmp);
                           end;
                        else
                           Ptr_R := IV.Reg;
                        end if;
                     end;
                     Emit_Call_Or_Invoke
                       (Ctx, "@__ada_bio_write",
                        To_String (FH_V.Reg) & ", " & To_String (Ptr_R) & ", " & Pir_Emit.Img (ISz) & ", " & To_String (Idx64),
                        "void", Dummy);
                  end if;
                  return Res;
               end;
            elsif Subp_Low = "end_of_file" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  R32  : Unbounded_String;
                  B    : constant String := Pir_Emit.Next_Reg (Ctx.E, "be");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_eof", To_String (FH_V.Reg), "i32", R32);
                  Pir_Emit.Emit_Inst (Ctx.E, B & " = cmp_ne.i32 " & To_String (R32) & ", 0");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (B);
                  return Res;
               end;
            elsif Subp_Low = "size" or else Subp_Low = "index" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  Fn   : constant String := (if Subp_Low = "size" then "@__ada_bio_size" else "@__ada_bio_index");
                  R64  : Unbounded_String;
                  RTI  : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, To_String (FH_V.Reg), "i64", R64);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := RTI.Pir_Type; Res.Align := RTI.Align;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (R64), "i64", To_String (RTI.Pir_Type), False));
                  return Res;
               end;
            elsif Subp_Low = "set_index" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  TV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "to"));
                  T64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), False);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_set_index", To_String (FH_V.Reg) & ", " & T64, "void", Dummy);
                  return Res;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 7. Ada.Exceptions
      -- =====================================================================
      if Pkg_Path = "ada.exceptions" then
         declare
            Dummy : Unbounded_String;
         begin
            if Subp_Low = "raise_exception" then
               Handled := True;
               declare
                  EV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "e"));
                  ME   : constant Node_Id := Formal_By_Name (Formals, "message");
                  EPtr : constant String := Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), "ptr", True);
                  NZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "enz");
                  Do_R : constant String := Pir_Emit.Next_Label (Ctx.E, "er");
                  Skip : constant String := Pir_Emit.Next_Label (Ctx.E, "es");
                  MP   : Unbounded_String := To_Unbounded_String ("null");
                  ML32 : Unbounded_String := To_Unbounded_String ("0");
               begin
                  if Node_Valid (ME) then
                     declare
                        MV   : constant Expr_Val := Emit_Expr (Ctx, ME);
                        ML64 : Unbounded_String;
                     begin
                        Get_Str_Ptr_Len64 (Ctx, MV, MP, ML64);
                        ML32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (ML64), "i64", "i32", False));
                     end;
                  end if;
                  -- RM 11.4.1(10): Raise_Exception (Null_Id) does nothing
                  Pir_Emit.Emit_Inst (Ctx.E, NZ & " = cmp_ne.ptr " & EPtr & ", null");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Do_R & ", " & Skip);
                  Pir_Emit.Emit_Label (Ctx.E, Do_R);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_raise_msg", EPtr & ", " & To_String (MP) & ", " & To_String (ML32), "void", Dummy);
                  Pir_Emit.Emit_Term (Ctx.E, "unreachable");
                  Pir_Emit.Emit_Label (Ctx.E, Skip);
                  return Res;
               end;

            elsif Subp_Low = "reraise_occurrence" then
               Handled := True;
               declare
                  XV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "x"));
                  IDP  : Unbounded_String;
                  NZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rnz");
                  Do_R : constant String := Pir_Emit.Next_Label (Ctx.E, "rr_d");
                  Skip : constant String := Pir_Emit.Next_Label (Ctx.E, "rr_s");
               begin
                  -- RM 11.4.1(14): Reraise_Occurrence (Null_Occurrence) does nothing
                  Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", To_String (XV.Reg), "ptr", IDP, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, NZ & " = cmp_ne.ptr " & To_String (IDP) & ", null");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Do_R & ", " & Skip);
                  Pir_Emit.Emit_Label (Ctx.E, Do_R);
                  Emit_Raise_Occurrence (Ctx, To_String (XV.Reg));
                  Pir_Emit.Emit_Label (Ctx.E, Skip);
                  return Res;
               end;

            elsif Subp_Low = "exception_identity" then
               Handled := True;
               declare
                  XV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "x"));
                  IDP : Unbounded_String;
                  RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", To_String (XV.Reg), "ptr", IDP, Nounwind => True);
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := Ret_T;
                  Res.Pir_Type := RTI.Pir_Type;
                  Res.Align    := 8;
                  Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (IDP), "ptr", To_String (RTI.Pir_Type), True));
                  return Res;
               end;

            elsif Subp_Low = "exception_name" then
               Handled := True;
               declare
                  AE   : constant Node_Id := Effective_Actual (Formals.Element (1));
                  AV   : constant Expr_Val := Emit_Expr (Ctx, AE);
                  IDP  : Unbounded_String;
                  IsZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "enz");
                  Len  : Unbounded_String;
               begin
                  if AV.Kind = EK_Scalar then
                     IDP := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "ptr", True));
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", To_String (AV.Reg), "ptr", IDP, Nounwind => True);
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.ptr " & To_String (IDP) & ", null");
                  Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", To_String (IDP), "i32", Len, Nounwind => True);
                  return Make_Str_Slice (Ctx, To_String (IDP), To_String (Len));
               end;

            elsif Subp_Low = "exception_information" then
               Handled := True;
               declare
                  XV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  IDP  : Unbounded_String;
                  IsZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eiz");
                  Buf  : Unbounded_String;
                  Len  : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", To_String (XV.Reg), "ptr", IDP, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.ptr " & To_String (IDP) & ", null");
                  Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "512, 1", "ptr", Buf, Nounwind => True);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_exc_info", To_String (XV.Reg) & ", " & To_String (Buf), "i32", Len, Nounwind => True);
                  return Make_Str_Slice (Ctx, To_String (Buf), To_String (Len));
               end;

            elsif Subp_Low = "exception_message" then
               Handled := True;
               declare
                  XV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "x"));
                  IDP : Unbounded_String;
                  IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "emz");
                  MP  : Unbounded_String;
                  ML  : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", To_String (XV.Reg), "ptr", IDP, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.ptr " & To_String (IDP) & ", null");
                  Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_occ_msg_ptr", To_String (XV.Reg), "ptr", MP, Nounwind => True);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_occ_msg_len", To_String (XV.Reg), "i32", ML, Nounwind => True);
                  return Make_Str_Slice (Ctx, To_String (MP), To_String (ML));
               end;

            elsif Subp_Low = "save_occurrence" then
               Handled := True;
               if Is_Func then
                  declare
                     SV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                     Mem : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", "272", "ptr", Mem, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (SV.Reg) & ", 272, align 8");
                     Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
                     Res.Reg := Mem;
                     return Res;
                  end;
               else
                  declare
                     TL : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "target"));
                     SV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (TL.Reg) & ", " & To_String (SV.Reg) & ", 272, align 8");
                     return Res;
                  end;
               end if;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 8. Ada.Tags
      -- =====================================================================
      if Pkg_Path = "ada.tags" then
         if Subp_Low = "expanded_name" or else Subp_Low = "external_tag" then
            Handled := True;
            declare
               TV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               TP  : constant String := Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "ptr", True);
               Fn  : constant String := (if Subp_Low = "expanded_name" then "@__ada_tag_expanded_name" else "@__ada_tag_external_tag");
               CS  : Unbounded_String;
               Len : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, Fn, TP, "ptr", CS, Nounwind => True);
               Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", To_String (CS), "i32", Len, Nounwind => True);
               return Make_Str_Slice (Ctx, To_String (CS), To_String (Len));
            end;
         elsif Subp_Low = "internal_tag" then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               SP   : Unbounded_String;
               SL64 : Unbounded_String;
               TP   : Unbounded_String;
               RTI  : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL64);
               declare
                  SL32 : constant String := Emit_Int_Convert (Ctx, To_String (SL64), "i64", "i32", False);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tag_lookup_external", To_String (SP) & ", " & SL32, "ptr", TP);
               end;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Ret_T;
               Res.Pir_Type := RTI.Pir_Type;
               Res.Align    := 8;
               Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (TP), "ptr", To_String (RTI.Pir_Type), True));
               return Res;
            end;
         end if;
      end if;

      -- =====================================================================
      -- 9. Ada.Calendar & Calendar
      -- =====================================================================
      if Pkg_Path = "ada.calendar" or else Pkg_Path = "calendar" then
         if Subp_Low = "clock" then
            Handled := True;
            declare
               C64 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_clock_ns", "", "i64", C64, Nounwind => True);
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               Res.Reg := C64;
               return Res;
            end;
         elsif Subp_Low = "time_of" then
            Handled := True;
            declare
               YV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "year"));
               MV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "month"));
               DV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "day"));
               SE  : constant Node_Id := Formal_By_Name (Formals, "seconds");
               Y32 : constant String := Emit_Int_Convert (Ctx, To_String (YV.Reg), To_String (YV.Pir_Type), "i32", False);
               M32 : constant String := Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", False);
               D32 : constant String := Emit_Int_Convert (Ctx, To_String (DV.Reg), To_String (DV.Pir_Type), "i32", False);
               S64 : constant String := (if Node_Valid (SE) then Emit_Duration_Ns (Ctx, SE) else "0");
               T64 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_cal_time_of", Y32 & ", " & M32 & ", " & D32 & ", " & S64, "i64", T64);
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               Res.Reg := T64;
               return Res;
            end;
         elsif Subp_Low = "split" then
            Handled := True;
            declare
               DtV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "date"));
               Y_Act : constant Node_Id  := Formal_By_Name (Formals, "year");
               M_Act : constant Node_Id  := Formal_By_Name (Formals, "month");
               D_Act : constant Node_Id  := Formal_By_Name (Formals, "day");
               S_Act : constant Node_Id  := Formal_By_Name (Formals, "seconds");
               YL    : constant Expr_Val := Emit_LValue (Ctx, Y_Act);
               ML    : constant Expr_Val := Emit_LValue (Ctx, M_Act);
               DL    : constant Expr_Val := Emit_LValue (Ctx, D_Act);
               SL    : constant Expr_Val := Emit_LValue (Ctx, S_Act);
               YA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sy");
               MA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sm");
               DA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sd");
               SA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "ss");
               Dummy : Unbounded_String;

               procedure Store_Split_Out
                 (LV      : Expr_Val;
                  Tmp_Ptr : String;
                  Src_Pir : String;
                  Src_Aln : Natural)
               is
                  LTI  : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                  LPir : constant String    := To_String (LTI.Pir_Type);
                  Raw  : constant String    := Pir_Emit.Next_Reg (Ctx.E, "spv");
                  Val  : Unbounded_String;
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Raw & " = load." & Src_Pir & " " & Tmp_Ptr & ", align " & Pir_Emit.Img (Src_Aln));
                  if Src_Pir /= LPir then
                     Val := To_Unbounded_String (Emit_Int_Convert (Ctx, Raw, Src_Pir, LPir, LTI.Is_Unsigned));
                  else
                     Val := To_Unbounded_String (Raw);
                  end if;
                  if Ctx.Enable_Checks and then Node_Valid (LV.Ada_Type) then
                     Emit_Range_Check (Ctx, To_String (Val), LPir, LV.Ada_Type);
                  end if;
                  Emit_Store_Scalar_To_LValue
                    (Ctx           => Ctx,
                     Dst_Addr      => To_String (LV.Reg),
                     Dst_Pir       => LPir,
                     Dst_Aln       => Natural'Max (1, Natural'Min (Natural'Max (1, LV.Align), Natural'Max (1, LTI.Align))),
                     Val_Reg       => To_String (Val),
                     Is_Bitfield   => LV.Is_Bitfield,
                     Bit_Off       => LV.Bit_Off,
                     Bit_Size      => LV.Bit_Size,
                     Span_Bytes    => LV.Field_Span_Bytes,
                     Is_Bit_Packed => LV.Is_Bit_Packed,
                     Bit_Idx_Reg   => To_String (LV.Bit_Idx_Reg));
               end Store_Split_Out;
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, YA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, MA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, DA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, SA & " = alloca i64, align 8");
               Emit_Call_Or_Invoke
                 (Ctx, "@__ada_cal_split",
                  To_String (DtV.Reg) & ", " & YA & ", " & MA & ", " & DA & ", " & SA,
                  "void", Dummy);
               Store_Split_Out (YL, YA, "i32", 4);
               Store_Split_Out (ML, MA, "i32", 4);
               Store_Split_Out (DL, DA, "i32", 4);
               Store_Split_Out (SL, SA, "i64", 8);
               return Res;
            end;
         elsif Subp_Low = "year" or else Subp_Low = "month" or else Subp_Low = "day" or else Subp_Low = "seconds" then
            Handled := True;
            declare
               DtV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               YA    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cy");
               MA    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cm");
               DA    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cd");
               SA    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cs");
               Dummy : Unbounded_String;
               LV    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cv");
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, YA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, MA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, DA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, SA & " = alloca i64, align 8");
               Emit_Call_Or_Invoke (Ctx, "@__ada_cal_split", To_String (DtV.Reg) & ", " & YA & ", " & MA & ", " & DA & ", " & SA, "void", Dummy);
               if Subp_Low = "seconds" then
                  Pir_Emit.Emit_Inst (Ctx.E, LV & " = load.i64 " & SA & ", align 8");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               else
                  declare
                     Ptr : constant String := (if Subp_Low = "year" then YA elsif Subp_Low = "month" then MA else DA);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, LV & " = load.i32 " & Ptr & ", align 4");
                     Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  end;
               end if;
               Res.Reg := To_Unbounded_String (LV);
               return Res;
            end;
         elsif Subp_Low = """+""" or else Subp_Low = """-"""
           or else Subp_Low = """<""" or else Subp_Low = """<="""
           or else Subp_Low = """>""" or else Subp_Low = """>="""
           or else Subp_Low = """=""" or else Subp_Low = """/="""
         then
            Handled := True;
            declare
               FP1   : constant Formal_Param := Formals.Element (1);
               FP2   : constant Formal_Param := Formals.Element (2);
               AE1   : constant Node_Id := Effective_Actual (FP1);
               AE2   : constant Node_Id := Effective_Actual (FP2);
               Is_D1 : constant Boolean :=
                 Node_Valid (FP1.Param_Type)
                 and then ((Ctx.Sem /= null and then Base_Type_Decl (FP1.Param_Type) = Base_Type_Decl (Ctx.Sem.Std.Duration_Decl))
                           or else Is_Fixed_Point (FP1.Param_Type) or else Is_Floating_Point (FP1.Param_Type));
               Is_D2 : constant Boolean :=
                 Node_Valid (FP2.Param_Type)
                 and then ((Ctx.Sem /= null and then Base_Type_Decl (FP2.Param_Type) = Base_Type_Decl (Ctx.Sem.Std.Duration_Decl))
                           or else Is_Fixed_Point (FP2.Param_Type) or else Is_Floating_Point (FP2.Param_Type));
               L64   : Unbounded_String;
               R64   : Unbounded_String;
               Out_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "cal");
            begin
               if Is_D1 then
                  L64 := To_Unbounded_String (Emit_Duration_Ns (Ctx, AE1));
               else
                  declare
                     L_V : constant Expr_Val := Emit_Expr (Ctx, AE1);
                  begin
                     L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (L_V.Reg), To_String (L_V.Pir_Type), False));
                  end;
               end if;
               if Is_D2 then
                  R64 := To_Unbounded_String (Emit_Duration_Ns (Ctx, AE2));
               else
                  declare
                     R_V : constant Expr_Val := Emit_Expr (Ctx, AE2);
                  begin
                     R64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (R_V.Reg), To_String (R_V.Pir_Type), False));
                  end;
               end if;
               if Subp_Low = """+""" then
                  Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = add.i64 " & To_String (L64) & ", " & To_String (R64));
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               elsif Subp_Low = """-""" then
                  Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = sub.i64 " & To_String (L64) & ", " & To_String (R64));
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               else
                  declare
                     Cmp : constant String :=
                       (if Subp_Low = """<""" then "cmp_lt_s.i64"
                        elsif Subp_Low = """<=""" then "cmp_le_s.i64"
                        elsif Subp_Low = """>""" then "cmp_gt_s.i64"
                        elsif Subp_Low = """>=""" then "cmp_ge_s.i64"
                        elsif Subp_Low = """=""" then "cmp_eq.i64"
                        else "cmp_ne.i64");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = " & Cmp & " " & To_String (L64) & ", " & To_String (R64));
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  end;
               end if;
               Res.Reg := To_Unbounded_String (Out_R);
               return Res;
            end;
         end if;
      end if;

      -- =====================================================================
      -- 10. Ada.Real_Time
      -- =====================================================================
      if Pkg_Path = "ada.real_time" then
         if Subp_Low = "clock" then
            Handled := True;
            declare
               C64 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_mono_clock_ns", "", "i64", C64, Nounwind => True);
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               Res.Reg := C64;
               return Res;
            end;
         elsif Subp_Low = "to_duration" then
            Handled := True;
            declare
               AV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
            begin
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               Res.Reg := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False));
               return Res;
            end;
         elsif Subp_Low = "to_time_span" then
            Handled := True;
            declare
               Ns : constant String := Emit_Duration_Ns (Ctx, Effective_Actual (Formals.Element (1)));
            begin
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               Res.Reg := To_Unbounded_String (Ns);
               return Res;
            end;
         elsif Subp_Low = "split" then
            Handled := True;
            declare
               TV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "t"));
               SCL  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "sc"));
               TSL  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "ts"));
               T64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), False);
               Bill : constant String := Emit_Int_Const (Ctx, 1_000_000_000, "i64", "rtb");
               Q    : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtq");
               R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtr");
               Neg  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtn");
               Qm1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtqm");
               RpB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtrp");
               SC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtsc");
               TS   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtts");
               SCTI : constant Type_Info := Get_Type_Info (Ctx, SCL.Ada_Type);
               TSTI : constant Type_Info := Get_Type_Info (Ctx, TSL.Ada_Type);
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Q   & " = div_s.i64 " & T64 & ", " & Bill);
               Pir_Emit.Emit_Inst (Ctx.E, R   & " = rem_s.i64 " & T64 & ", " & Bill);
               Pir_Emit.Emit_Inst (Ctx.E, Neg & " = cmp_lt_s.i64 " & R & ", 0");
               Pir_Emit.Emit_Inst (Ctx.E, Qm1 & " = sub.i64 " & Q & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, RpB & " = add.i64 " & R & ", " & Bill);
               Pir_Emit.Emit_Inst (Ctx.E, SC  & " = select.i64 " & Neg & ", " & Qm1 & ", " & Q);
               Pir_Emit.Emit_Inst (Ctx.E, TS  & " = select.i64 " & Neg & ", " & RpB & ", " & R);
               declare
                  SCV : constant String := Emit_Int_Convert (Ctx, SC, "i64", To_String (SCTI.Pir_Type), False);
                  TSV : constant String := Emit_Int_Convert (Ctx, TS, "i64", To_String (TSTI.Pir_Type), False);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, "store." & To_String (SCTI.Pir_Type) & " " & SCV & ", " & To_String (SCL.Reg) & ", align " & Pir_Emit.Img (SCTI.Align));
                  Pir_Emit.Emit_Inst (Ctx.E, "store." & To_String (TSTI.Pir_Type) & " " & TSV & ", " & To_String (TSL.Reg) & ", align " & Pir_Emit.Img (TSTI.Align));
               end;
               return Res;
            end;
         elsif Subp_Low = "time_of" then
            Handled := True;
            declare
               SCV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "sc"));
               TSV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "ts"));
               SC64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (SCV.Reg), To_String (SCV.Pir_Type), False);
               TS64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (TSV.Reg), To_String (TSV.Pir_Type), False);
               Bill : constant String := Emit_Int_Const (Ctx, 1_000_000_000, "i64", "rtb");
               Mul  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rtm");
               Sum  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rts");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Mul & " = mul.i64 " & SC64 & ", " & Bill);
               Pir_Emit.Emit_Inst (Ctx.E, Sum & " = add.i64 " & Mul & ", " & TS64);
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               Res.Reg := To_Unbounded_String (Sum);
               return Res;
            end;
         elsif Subp_Low = "nanoseconds" or else Subp_Low = "microseconds"
           or else Subp_Low = "milliseconds" or else Subp_Low = "seconds" or else Subp_Low = "minutes"
         then
            Handled := True;
            declare
               AV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               A64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False);
               Mult : constant String :=
                 (if Subp_Low = "nanoseconds" then "1"
                  elsif Subp_Low = "microseconds" then "1000"
                  elsif Subp_Low = "milliseconds" then "1000000"
                  elsif Subp_Low = "seconds" then "1000000000"
                  else "60000000000");
               R64  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rt");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, R64 & " = mul.i64 " & A64 & ", " & Mult);
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               Res.Reg := To_Unbounded_String (R64);
               return Res;
            end;
         elsif Subp_Low = """+""" or else Subp_Low = """-""" or else Subp_Low = """*"""
           or else Subp_Low = """/""" or else Subp_Low = """abs"""
           or else Subp_Low = """<""" or else Subp_Low = """<="""
           or else Subp_Low = """>""" or else Subp_Low = """>="""
           or else Subp_Low = """=""" or else Subp_Low = """/="""
         then
            Handled := True;
            if Natural (Formals.Length) = 1 then
               declare
                  AV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  A64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False);
                  Out_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "rt");
               begin
                  if Subp_Low = """-""" then
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = neg.i64 " & A64);
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = abs.i64 " & A64);
                  end if;
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (Out_R);
                  return Res;
               end;
            else
               declare
                  LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False);
                  R64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RV.Reg), To_String (RV.Pir_Type), False);
                  Out_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "rt");
               begin
                  if Subp_Low = """+""" then
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = add.i64 " & L64 & ", " & R64);
                  elsif Subp_Low = """-""" then
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = sub.i64 " & L64 & ", " & R64);
                  elsif Subp_Low = """*""" then
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = mul.i64 " & L64 & ", " & R64);
                  elsif Subp_Low = """/""" then
                     Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = div_s.i64 " & L64 & ", " & R64);
                  else
                     declare
                        Cmp : constant String :=
                          (if Subp_Low = """<""" then "cmp_lt_s.i64"
                           elsif Subp_Low = """<=""" then "cmp_le_s.i64"
                           elsif Subp_Low = """>""" then "cmp_gt_s.i64"
                           elsif Subp_Low = """>=""" then "cmp_ge_s.i64"
                           elsif Subp_Low = """=""" then "cmp_eq.i64"
                           else "cmp_ne.i64");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = " & Cmp & " " & L64 & ", " & R64);
                        Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                        Res.Reg := To_Unbounded_String (Out_R);
                        return Res;
                     end;
                  end if;
                  declare
                     RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := RTI.Pir_Type; Res.Align := RTI.Align;
                     Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, Out_R, "i64", To_String (RTI.Pir_Type), False));
                     return Res;
                  end;
               end;
            end if;
         end if;
      end if;

      -- =====================================================================
      -- 11. Ada.Command_Line
      -- =====================================================================
      if Pkg_Path = "ada.command_line" then
         if Subp_Low = "argument_count" then
            Handled := True;
            declare
               R32 : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_cmd_arg_count", "", "i32", R32, Nounwind => True);
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
               Res.Reg := R32;
               return Res;
            end;
         elsif Subp_Low = "argument" or else Subp_Low = "command_name" then
            Handled := True;
            declare
               Idx32 : Unbounded_String := To_Unbounded_String ("0");
               CP    : Unbounded_String;
               Len   : Unbounded_String;
            begin
               if Subp_Low = "argument" then
                  declare
                     AV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  begin
                     Idx32 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i32", False));
                  end;
               end if;
               Emit_Call_Or_Invoke (Ctx, "@__ada_cmd_arg_ptr", To_String (Idx32), "ptr", CP);
               Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", To_String (CP), "i32", Len, Nounwind => True);
               return Make_Str_Slice (Ctx, To_String (CP), To_String (Len));
            end;
         elsif Subp_Low = "set_exit_status" then
            Handled := True;
            declare
               AV    : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               C32   : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), "i32", False);
               Dummy : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_cmd_set_exit_status", C32, "void", Dummy, Nounwind => True);
               return Res;
            end;
         end if;
      end if;

      -- =====================================================================
      -- 12. Ada.Numerics.Elementary_Functions / Generic_Elementary_Functions
      -- =====================================================================
      if Pkg_Path = "ada.numerics.elementary_functions"
        or else Pkg_Path = "ada.numerics.generic_elementary_functions"
      then
         declare
            RTI   : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
            R_Pir : constant String := (if RTI.Is_Float then To_String (RTI.Pir_Type) else "f64");
            A1    : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
            X64   : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (A1.Reg), A1.Ada_Type, To_String (A1.Pir_Type), Nil_Node_Id, "f64", False);
            Out64 : Unbounded_String;
            Z_F   : constant String := Emit_Float_Const (Ctx, 0.0, "f64", "efz");
            One_F : constant String := Emit_Float_Const (Ctx, 1.0, "f64", "ef1");
            TwoP  : constant String := Emit_Float_Const (Ctx, 6.28318530717958647692, "f64", "eftp");

            procedure Check_Arg_Err (Cond : String) is
            begin
               Emit_Check_Fail_If (Ctx, Cond, "@__ada_exc_argument_error");
            end Check_Arg_Err;

            procedure Check_Cycle (C64 : String) is
               Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyb");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Bad & " = fcmp_ule.f64 " & C64 & ", " & Z_F);
               Check_Arg_Err (Bad);
            end Check_Cycle;

            function Scale_Out_Cycle (Val64, Cyc64 : String) return String is
               M : constant String := Pir_Emit.Next_Reg (Ctx.E, "cym");
               D : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyd");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, M & " = fmul.f64 " & Val64 & ", " & Cyc64);
               Pir_Emit.Emit_Inst (Ctx.E, D & " = fdiv.f64 " & M & ", " & TwoP);
               return D;
            end Scale_Out_Cycle;
         begin
            if Subp_Low = "sqrt" then
               Handled := True;
               declare
                  Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "sqn");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Neg & " = fcmp_ult.f64 " & X64 & ", " & Z_F);
                  Check_Arg_Err (Neg);
               end;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_sqrt", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "exp" then
               Handled := True;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_exp", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "log" then
               Handled := True;
               declare
                  Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "lgn");
                  IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "lgz");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Neg & " = fcmp_ult.f64 " & X64 & ", " & Z_F);
                  Check_Arg_Err (Neg);
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = fcmp_oeq.f64 " & X64 & ", " & Z_F);
                  Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
               end;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_log", X64, "f64", Out64, Nounwind => True);
               if Natural (Formals.Length) >= 2 and then Node_Valid (Effective_Actual (Formals.Element (2))) then
                  declare
                     A2  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                     B64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (A2.Reg), A2.Ada_Type, To_String (A2.Pir_Type), Nil_Node_Id, "f64", False);
                     BLe : constant String := Pir_Emit.Next_Reg (Ctx.E, "lgbl");
                     B1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "lgb1");
                     BB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "lgbb");
                     LB  : Unbounded_String;
                     Q   : constant String := Pir_Emit.Next_Reg (Ctx.E, "lg");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, BLe & " = fcmp_ule.f64 " & B64 & ", " & Z_F);
                     Pir_Emit.Emit_Inst (Ctx.E, B1  & " = fcmp_oeq.f64 " & B64 & ", " & One_F);
                     Pir_Emit.Emit_Inst (Ctx.E, BB  & " = or.i8 " & BLe & ", " & B1);
                     Check_Arg_Err (BB);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_f64_log", B64, "f64", LB, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, Q & " = fdiv.f64 " & To_String (Out64) & ", " & To_String (LB));
                     Out64 := To_Unbounded_String (Q);
                  end;
               end if;

            elsif Subp_Low = """**""" then
               Handled := True;
               declare
                  A2   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  Y64  : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (A2.Reg), A2.Ada_Type, To_String (A2.Pir_Type), Nil_Node_Id, "f64", False);
                  XNeg : constant String := Pir_Emit.Next_Reg (Ctx.E, "pwn");
                  XZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "pwz");
                  YZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "pwyz");
                  YNeg : constant String := Pir_Emit.Next_Reg (Ctx.E, "pwyn");
                  ZZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "pwzz");
                  BadA : constant String := Pir_Emit.Next_Reg (Ctx.E, "pwba");
                  BadC : constant String := Pir_Emit.Next_Reg (Ctx.E, "pwbc");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, XNeg & " = fcmp_ult.f64 " & X64 & ", " & Z_F);
                  Pir_Emit.Emit_Inst (Ctx.E, XZ   & " = fcmp_oeq.f64 " & X64 & ", " & Z_F);
                  Pir_Emit.Emit_Inst (Ctx.E, YZ   & " = fcmp_oeq.f64 " & Y64 & ", " & Z_F);
                  Pir_Emit.Emit_Inst (Ctx.E, YNeg & " = fcmp_olt.f64 " & Y64 & ", " & Z_F);
                  Pir_Emit.Emit_Inst (Ctx.E, ZZ   & " = and.i8 " & XZ & ", " & YZ);
                  Pir_Emit.Emit_Inst (Ctx.E, BadA & " = or.i8 " & XNeg & ", " & ZZ);
                  Check_Arg_Err (BadA);
                  Pir_Emit.Emit_Inst (Ctx.E, BadC & " = and.i8 " & XZ & ", " & YNeg);
                  Emit_Check_Fail_If (Ctx, BadC, Constraint_Error_Tag (Ctx));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_pow", X64 & ", " & Y64, "f64", Out64, Nounwind => True);
               end;

            elsif Subp_Low = "sin" or else Subp_Low = "cos" or else Subp_Low = "tan" or else Subp_Low = "cot" then
               Handled := True;
               declare
                  Arg64 : Unbounded_String := To_Unbounded_String (X64);
                  Fn    : constant String :=
                    (if Subp_Low = "sin" then "@__ada_f64_sin"
                     elsif Subp_Low = "cos" then "@__ada_f64_cos"
                     else "@__ada_f64_tan");
               begin
                  if Natural (Formals.Length) >= 2 and then Node_Valid (Effective_Actual (Formals.Element (2))) then
                     declare
                        A2  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                        C64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (A2.Reg), A2.Ada_Type, To_String (A2.Pir_Type), Nil_Node_Id, "f64", False);
                        M   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cy");
                        D   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cd");
                     begin
                        Check_Cycle (C64);
                        Pir_Emit.Emit_Inst (Ctx.E, M & " = fmul.f64 " & X64 & ", " & TwoP);
                        Pir_Emit.Emit_Inst (Ctx.E, D & " = fdiv.f64 " & M & ", " & C64);
                        Arg64 := To_Unbounded_String (D);
                     end;
                  end if;
                  if Subp_Low = "cot" then
                     declare
                        TV  : Unbounded_String;
                        IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctz");
                        Inv : constant String := Pir_Emit.Next_Reg (Ctx.E, "cti");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_f64_tan", To_String (Arg64), "f64", TV, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = fcmp_oeq.f64 " & To_String (TV) & ", " & Z_F);
                        Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                        Pir_Emit.Emit_Inst (Ctx.E, Inv & " = fdiv.f64 " & One_F & ", " & To_String (TV));
                        Out64 := To_Unbounded_String (Inv);
                     end;
                  else
                     Emit_Call_Or_Invoke (Ctx, Fn, To_String (Arg64), "f64", Out64, Nounwind => True);
                  end if;
               end;

            elsif Subp_Low = "arcsin" or else Subp_Low = "arccos" then
               Handled := True;
               declare
                  AX  : constant String := Pir_Emit.Next_Reg (Ctx.E, "asx");
                  Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "asb");
                  Fn  : constant String := (if Subp_Low = "arcsin" then "@__ada_f64_asin" else "@__ada_f64_acos");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, AX  & " = fabs.f64 " & X64);
                  Pir_Emit.Emit_Inst (Ctx.E, Bad & " = fcmp_ugt.f64 " & AX & ", " & One_F);
                  Check_Arg_Err (Bad);
                  Emit_Call_Or_Invoke (Ctx, Fn, X64, "f64", Out64, Nounwind => True);
                  if Natural (Formals.Length) >= 2 and then Node_Valid (Effective_Actual (Formals.Element (2))) then
                     declare
                        A2  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                        C64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (A2.Reg), A2.Ada_Type, To_String (A2.Pir_Type), Nil_Node_Id, "f64", False);
                     begin
                        Check_Cycle (C64);
                        Out64 := To_Unbounded_String (Scale_Out_Cycle (To_String (Out64), C64));
                     end;
                  end if;
               end;

            elsif Subp_Low = "arctan" or else Subp_Low = "arccot" then
               Handled := True;
               declare
                  YE  : constant Node_Id := Formal_By_Name (Formals, "y");
                  XE  : constant Node_Id := Formal_By_Name (Formals, "x");
                  CE  : constant Node_Id := Formal_By_Name (Formals, "cycle");
                  Y64 : Unbounded_String := To_Unbounded_String (One_F);
                  XV64 : Unbounded_String := To_Unbounded_String (One_F);
                  YZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "atyz");
                  XZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "atxz");
                  BZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "atbz");
               begin
                  if Subp_Low = "arctan" then
                     Y64 := To_Unbounded_String (X64);
                     if Node_Valid (XE) then
                        declare
                           XV : constant Expr_Val := Emit_Expr (Ctx, XE);
                        begin
                           XV64 := To_Unbounded_String (Emit_Typed_Scalar_Convert (Ctx, To_String (XV.Reg), XV.Ada_Type, To_String (XV.Pir_Type), Nil_Node_Id, "f64", False));
                        end;
                     end if;
                  else
                     -- Arccot (X, Y := 1.0 [, Cycle]) = atan2 (Y, X)
                     XV64 := To_Unbounded_String (X64);
                     if Node_Valid (YE) then
                        declare
                           YV : constant Expr_Val := Emit_Expr (Ctx, YE);
                        begin
                           Y64 := To_Unbounded_String (Emit_Typed_Scalar_Convert (Ctx, To_String (YV.Reg), YV.Ada_Type, To_String (YV.Pir_Type), Nil_Node_Id, "f64", False));
                        end;
                     end if;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, YZ & " = fcmp_oeq.f64 " & To_String (Y64) & ", " & Z_F);
                  Pir_Emit.Emit_Inst (Ctx.E, XZ & " = fcmp_oeq.f64 " & To_String (XV64) & ", " & Z_F);
                  Pir_Emit.Emit_Inst (Ctx.E, BZ & " = and.i8 " & YZ & ", " & XZ);
                  Check_Arg_Err (BZ);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_atan2", To_String (Y64) & ", " & To_String (XV64), "f64", Out64, Nounwind => True);
                  if Node_Valid (CE) then
                     declare
                        CV  : constant Expr_Val := Emit_Expr (Ctx, CE);
                        C64 : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (CV.Reg), CV.Ada_Type, To_String (CV.Pir_Type), Nil_Node_Id, "f64", False);
                     begin
                        Check_Cycle (C64);
                        Out64 := To_Unbounded_String (Scale_Out_Cycle (To_String (Out64), C64));
                     end;
                  end if;
               end;

            elsif Subp_Low = "sinh" then
               Handled := True;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_sinh", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "cosh" then
               Handled := True;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_cosh", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "tanh" then
               Handled := True;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_tanh", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "coth" then
               Handled := True;
               declare
                  IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "chz");
                  ShV : Unbounded_String;
                  ChV : Unbounded_String;
                  Q   : constant String := Pir_Emit.Next_Reg (Ctx.E, "chq");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = fcmp_oeq.f64 " & X64 & ", " & Z_F);
                  Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_cosh", X64, "f64", ChV, Nounwind => True);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_sinh", X64, "f64", ShV, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, Q & " = fdiv.f64 " & To_String (ChV) & ", " & To_String (ShV));
                  Out64 := To_Unbounded_String (Q);
               end;

            elsif Subp_Low = "arcsinh" then
               Handled := True;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_asinh", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "arccosh" then
               Handled := True;
               declare
                  Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "achb");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Bad & " = fcmp_ult.f64 " & X64 & ", " & One_F);
                  Check_Arg_Err (Bad);
               end;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_acosh", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "arctanh" then
               Handled := True;
               declare
                  AX   : constant String := Pir_Emit.Next_Reg (Ctx.E, "athx");
                  BadA : constant String := Pir_Emit.Next_Reg (Ctx.E, "athb");
                  BadC : constant String := Pir_Emit.Next_Reg (Ctx.E, "athc");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, AX   & " = fabs.f64 " & X64);
                  Pir_Emit.Emit_Inst (Ctx.E, BadA & " = fcmp_ugt.f64 " & AX & ", " & One_F);
                  Check_Arg_Err (BadA);
                  Pir_Emit.Emit_Inst (Ctx.E, BadC & " = fcmp_oeq.f64 " & AX & ", " & One_F);
                  Emit_Check_Fail_If (Ctx, BadC, Constraint_Error_Tag (Ctx));
               end;
               Emit_Call_Or_Invoke (Ctx, "@__ada_f64_atanh", X64, "f64", Out64, Nounwind => True);

            elsif Subp_Low = "arccoth" then
               Handled := True;
               declare
                  AX   : constant String := Pir_Emit.Next_Reg (Ctx.E, "actx");
                  BadA : constant String := Pir_Emit.Next_Reg (Ctx.E, "actb");
                  BadC : constant String := Pir_Emit.Next_Reg (Ctx.E, "actc");
                  Inv  : constant String := Pir_Emit.Next_Reg (Ctx.E, "acti");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, AX   & " = fabs.f64 " & X64);
                  Pir_Emit.Emit_Inst (Ctx.E, BadA & " = fcmp_ult.f64 " & AX & ", " & One_F);
                  Check_Arg_Err (BadA);
                  Pir_Emit.Emit_Inst (Ctx.E, BadC & " = fcmp_oeq.f64 " & AX & ", " & One_F);
                  Emit_Check_Fail_If (Ctx, BadC, Constraint_Error_Tag (Ctx));
                  Pir_Emit.Emit_Inst (Ctx.E, Inv & " = fdiv.f64 " & One_F & ", " & X64);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_atanh", Inv, "f64", Out64, Nounwind => True);
               end;
            end if;

            if Handled then
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Ret_T;
               Res.Pir_Type := To_Unbounded_String (R_Pir);
               Res.Align    := (if R_Pir = "f32" then 4 else 8);
               if R_Pir = "f32" then
                  declare
                     F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (Out64));
                     Res.Reg := To_Unbounded_String (F32);
                  end;
               else
                  Res.Reg := Out64;
               end if;
               return Res;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 12b. Ada.Numerics.Float_Random & Ada.Numerics.Discrete_Random
      -- =====================================================================
      if Pkg_Path = "ada.numerics.float_random" or else Pkg_Path = "ada.numerics.discrete_random" then
         declare
            Dummy : Unbounded_String;
         begin
            if Subp_Low = "reset" then
               Handled := True;
               declare
                  GV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "gen"));
                  InitE : constant Node_Id := Formal_By_Name (Formals, "initiator");
                  StE   : constant Node_Id := Formal_By_Name (Formals, "from_state");
               begin
                  if Node_Valid (StE) then
                     declare
                        SV : constant Expr_Val := Emit_Expr (Ctx, StE);
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (GV.Reg) & ", " & To_String (SV.Reg) & ", 16, align 8");
                     end;
                  elsif Node_Valid (InitE) then
                     declare
                        IV  : constant Expr_Val := Emit_Expr (Ctx, InitE);
                        S32 : constant String := Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "i32", False);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_rand_reset", To_String (GV.Reg) & ", " & S32 & ", 1", "void", Dummy, Nounwind => True);
                     end;
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_rand_reset", To_String (GV.Reg) & ", 0, 0", "void", Dummy, Nounwind => True);
                  end if;
                  return Res;
               end;
            elsif Subp_Low = "save" then
               Handled := True;
               declare
                  GV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "gen"));
                  TL : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "to_state"));
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (TL.Reg) & ", " & To_String (GV.Reg) & ", 16, align 8");
                  return Res;
               end;
            elsif Subp_Low = "random" then
               Handled := True;
               declare
                  GV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "gen"));
                  RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               begin
                  if Pkg_Path = "ada.numerics.float_random" then
                     declare
                        R64 : Unbounded_String;
                        R_Pir : constant String := (if RTI.Is_Float then To_String (RTI.Pir_Type) else "f32");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_rand_next_f64", To_String (GV.Reg), "f64", R64, Nounwind => True);
                        Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String (R_Pir);
                        Res.Align := (if R_Pir = "f32" then 4 else 8);
                        if R_Pir = "f32" then
                           declare
                              F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rf");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (R64));
                              Res.Reg := To_Unbounded_String (F32);
                           end;
                        else
                           Res.Reg := R64;
                        end if;
                        return Res;
                     end;
                  else
                     declare
                        U64   : Unbounded_String;
                        BTy   : Unbounded_String;
                        LoR   : Unbounded_String;
                        HiR   : Unbounded_String;
                        Lo64  : Unbounded_String;
                        Hi64  : Unbounded_String;
                        Diff  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rndd");
                        Span  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rnds");
                        IsZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rndz");
                        SafeS : constant String := Pir_Emit.Next_Reg (Ctx.E, "rndss");
                        One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "rnd1");
                        RemR  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rndr");
                        Val64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rndv");
                        Fin64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rndf");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_rand_next_u64", To_String (GV.Reg), "i64", U64, Nounwind => True);
                        Emit_Type_Bounds (Ctx, Ret_T, BTy, LoR, HiR);
                        if RTI.Has_Enum_Rep then
                           declare
                              LP : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (LoR), To_String (BTy), Ret_T);
                              HP : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (HiR), To_String (BTy), Ret_T);
                           begin
                              Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, LP, To_String (BTy), True));
                              Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, HP, To_String (BTy), True));
                           end;
                        else
                           Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LoR), To_String (BTy), RTI.Is_Unsigned));
                           Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (HiR), To_String (BTy), RTI.Is_Unsigned));
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, Diff  & " = sub.i64 " & To_String (Hi64) & ", " & To_String (Lo64));
                        Pir_Emit.Emit_Inst (Ctx.E, Span  & " = add.i64 " & Diff & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, IsZ   & " = cmp_eq.i64 " & Span & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, SafeS & " = select.i64 " & IsZ & ", " & One64 & ", " & Span);
                        Pir_Emit.Emit_Inst (Ctx.E, RemR  & " = rem_u.i64 " & To_String (U64) & ", " & SafeS);
                        Pir_Emit.Emit_Inst (Ctx.E, Val64 & " = add.i64 " & To_String (Lo64) & ", " & RemR);
                        Pir_Emit.Emit_Inst (Ctx.E, Fin64 & " = select.i64 " & IsZ & ", " & To_String (U64) & ", " & Val64);
                        declare
                           Nar : constant String := Emit_Int_Convert (Ctx, Fin64, "i64", To_String (RTI.Pir_Type), RTI.Is_Unsigned);
                           OutR : constant String :=
                             (if RTI.Has_Enum_Rep then Emit_Enum_Pos_To_Rep (Ctx, Nar, To_String (RTI.Pir_Type), Ret_T)
                              else Nar);
                        begin
                           Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := RTI.Pir_Type; Res.Align := RTI.Align;
                           Res.Reg := To_Unbounded_String (OutR);
                           return Res;
                        end;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 13. Ada.Characters.Handling (full ISO 8859-1 Latin-1)
      -- =====================================================================
      if Pkg_Path = "ada.characters.handling" then
         declare
            AE : constant Node_Id := Effective_Actual (Formals.Element (1));
            AV : constant Expr_Val := Emit_Expr (Ctx, AE);

            function Emit_In_Range_U8 (Ch : String; Lo, Hi : Integer_64) return String is
               C1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cl");
               C2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ch");
               R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cr");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_ge_u.i8 " & Ch & ", " & Pir_Emit.Img (Long_Long_Integer (Lo)));
               Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_le_u.i8 " & Ch & ", " & Pir_Emit.Img (Long_Long_Integer (Hi)));
               Pir_Emit.Emit_Inst (Ctx.E, R  & " = and.i8 " & C1 & ", " & C2);
               return R;
            end Emit_In_Range_U8;

            function Emit_Or2 (A, B : String) return String is
               R : constant String := Pir_Emit.Next_Reg (Ctx.E, "cor");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, R & " = or.i8 " & A & ", " & B);
               return R;
            end Emit_Or2;

            function Emit_Is_Upper_U8 (Ch : String) return String is
            begin
               return Emit_Or2
                 (Emit_Or2 (Emit_In_Range_U8 (Ch, 65, 90), Emit_In_Range_U8 (Ch, 192, 214)),
                  Emit_In_Range_U8 (Ch, 216, 222));
            end Emit_Is_Upper_U8;

            function Emit_Is_Lower_U8 (Ch : String) return String is
            begin
               return Emit_Or2
                 (Emit_Or2 (Emit_In_Range_U8 (Ch, 97, 122), Emit_In_Range_U8 (Ch, 223, 246)),
                  Emit_In_Range_U8 (Ch, 248, 255));
            end Emit_Is_Lower_U8;

            function Emit_Is_Letter_U8 (Ch : String) return String is
            begin
               return Emit_Or2 (Emit_Is_Upper_U8 (Ch), Emit_Is_Lower_U8 (Ch));
            end Emit_Is_Letter_U8;

            function Emit_Is_Graphic_U8 (Ch : String) return String is
            begin
               return Emit_Or2 (Emit_In_Range_U8 (Ch, 32, 126), Emit_In_Range_U8 (Ch, 160, 255));
            end Emit_Is_Graphic_U8;

            function Emit_Is_Basic_U8 (Ch : String) return String is
               C198 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb1");
               C208 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb2");
               C222 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb3");
               C223 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb4");
               C230 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb5");
               C240 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb6");
               C254 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb7");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, C198 & " = cmp_eq.i8 " & Ch & ", 198");
               Pir_Emit.Emit_Inst (Ctx.E, C208 & " = cmp_eq.i8 " & Ch & ", 208");
               Pir_Emit.Emit_Inst (Ctx.E, C222 & " = cmp_eq.i8 " & Ch & ", 222");
               Pir_Emit.Emit_Inst (Ctx.E, C223 & " = cmp_eq.i8 " & Ch & ", 223");
               Pir_Emit.Emit_Inst (Ctx.E, C230 & " = cmp_eq.i8 " & Ch & ", 230");
               Pir_Emit.Emit_Inst (Ctx.E, C240 & " = cmp_eq.i8 " & Ch & ", 240");
               Pir_Emit.Emit_Inst (Ctx.E, C254 & " = cmp_eq.i8 " & Ch & ", 254");
               return Emit_Or2
                 (Emit_Or2 (Emit_In_Range_U8 (Ch, 65, 90), Emit_In_Range_U8 (Ch, 97, 122)),
                  Emit_Or2
                    (Emit_Or2 (Emit_Or2 (C198, C208), Emit_Or2 (C222, C223)),
                     Emit_Or2 (Emit_Or2 (C230, C240), C254)));
            end Emit_Is_Basic_U8;

            function Emit_Case_Char (Ch : String; To_Up : Boolean) return String is
               Cond : constant String :=
                 (if To_Up then
                    Emit_Or2
                      (Emit_Or2 (Emit_In_Range_U8 (Ch, 97, 122), Emit_In_Range_U8 (Ch, 224, 246)),
                       Emit_In_Range_U8 (Ch, 248, 254))
                  else
                    Emit_Is_Upper_U8 (Ch));
               Sh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cs");
               Sel  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cc");
            begin
               if To_Up then
                  Pir_Emit.Emit_Inst (Ctx.E, Sh & " = sub.i8 " & Ch & ", 32");
               else
                  Pir_Emit.Emit_Inst (Ctx.E, Sh & " = add.i8 " & Ch & ", 32");
               end if;
               Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Cond & ", " & Sh & ", " & Ch);
               return Sel;
            end Emit_Case_Char;

            function Emit_To_Basic_Char (Ch : String) return String is
               Tbl  : constant String := Ensure_Latin1_To_Basic_Table (Ctx);
               TA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bta");
               C64  : constant String := Emit_Widen_To_I64 (Ctx, Ch, "i8", True);
               EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bep");
               OutC : constant String := Pir_Emit.Next_Reg (Ctx.E, "boc");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, TA   & " = addr " & Tbl);
               Pir_Emit.Emit_Inst (Ctx.E, EP   & " = ptr_add.i64 " & TA & ", " & C64);
               Pir_Emit.Emit_Inst (Ctx.E, OutC & " = load.i8 " & EP & ", align 1");
               return OutC;
            end Emit_To_Basic_Char;
         begin
            if AV.Kind = EK_Scalar then
               declare
                  Ch : constant String := To_String (AV.Reg);
               begin
                  if Subp_Low = "to_lower" or else Subp_Low = "to_upper" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Char_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Case_Char (Ch, Subp_Low = "to_upper"));
                     return Res;
                  elsif Subp_Low = "to_basic" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Char_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_To_Basic_Char (Ch));
                     return Res;
                  elsif Subp_Low = "is_lower" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Is_Lower_U8 (Ch));
                     return Res;
                  elsif Subp_Low = "is_upper" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Is_Upper_U8 (Ch));
                     return Res;
                  elsif Subp_Low = "is_basic" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Is_Basic_U8 (Ch));
                     return Res;
                  elsif Subp_Low = "is_digit" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_In_Range_U8 (Ch, 48, 57));
                     return Res;
                  elsif Subp_Low = "is_letter" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Is_Letter_U8 (Ch));
                     return Res;
                  elsif Subp_Low = "is_alphanumeric" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Or2 (Emit_Is_Letter_U8 (Ch), Emit_In_Range_U8 (Ch, 48, 57)));
                     return Res;
                  elsif Subp_Low = "is_hexadecimal_digit" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String
                       (Emit_Or2
                          (Emit_In_Range_U8 (Ch, 48, 57),
                           Emit_Or2 (Emit_In_Range_U8 (Ch, 65, 70), Emit_In_Range_U8 (Ch, 97, 102))));
                     return Res;
                  elsif Subp_Low = "is_control" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Or2 (Emit_In_Range_U8 (Ch, 0, 31), Emit_In_Range_U8 (Ch, 127, 159)));
                     return Res;
                  elsif Subp_Low = "is_graphic" then
                     Handled := True;
                     Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Emit_Is_Graphic_U8 (Ch));
                     return Res;
                  elsif Subp_Low = "is_special" then
                     Handled := True;
                     declare
                        G1 : constant String := Emit_Is_Graphic_U8 (Ch);
                        AN : constant String := Emit_Or2 (Emit_Is_Letter_U8 (Ch), Emit_In_Range_U8 (Ch, 48, 57));
                        N1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "s3");
                        R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "s4");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, N1 & " = xor.i8 " & AN & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, R  & " = and.i8 " & G1 & ", " & N1);
                        Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                        Res.Reg := To_Unbounded_String (R);
                        return Res;
                     end;
                  elsif Subp_Low = "is_iso_646" then
                     Handled := True;
                     declare
                        R : constant String := Pir_Emit.Next_Reg (Ctx.E, "i646");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, R & " = cmp_le_u.i8 " & Ch & ", 127");
                        Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                        Res.Reg := To_Unbounded_String (R);
                        return Res;
                     end;
                  elsif Subp_Low = "to_iso_646" then
                     Handled := True;
                     declare
                        SE   : constant Node_Id := Formal_By_Name (Formals, "substitute");
                        SubC : constant String := (if Node_Valid (SE) then To_String (Emit_Expr (Ctx, SE).Reg) else "32");
                        Ok   : constant String := Pir_Emit.Next_Reg (Ctx.E, "t6ok");
                        Sel  : constant String := Pir_Emit.Next_Reg (Ctx.E, "t6r");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i8 " & Ch & ", 127");
                        Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Ok & ", " & Ch & ", " & SubC);
                        Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                        Res.Reg := To_Unbounded_String (Sel);
                        return Res;
                     end;
                  elsif Subp_Low = "is_character" then
                     Handled := True;
                     declare
                        W16 : constant String := Emit_Int_Convert (Ctx, Ch, To_String (AV.Pir_Type), "i16", True);
                        R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ich");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, R & " = cmp_le_u.i16 " & W16 & ", 255");
                        Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                        Res.Reg := To_Unbounded_String (R);
                        return Res;
                     end;
                  elsif Subp_Low = "to_character" then
                     Handled := True;
                     declare
                        SE   : constant Node_Id := Formal_By_Name (Formals, "substitute");
                        SubC : constant String := (if Node_Valid (SE) then To_String (Emit_Expr (Ctx, SE).Reg) else "32");
                        W16  : constant String := Emit_Int_Convert (Ctx, Ch, To_String (AV.Pir_Type), "i16", True);
                        Ok   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcok");
                        C8   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc8");
                        Sel  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcr");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i16 " & W16 & ", 255");
                        Pir_Emit.Emit_Inst (Ctx.E, C8  & " = trunc.i8 " & W16);
                        Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Ok & ", " & C8 & ", " & SubC);
                        Res.Kind := EK_Scalar; Res.Ada_Type := Char_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                        Res.Reg := To_Unbounded_String (Sel);
                        return Res;
                     end;
                  elsif Subp_Low = "to_wide_character" then
                     Handled := True;
                     declare
                        W16 : constant String := Emit_Int_Convert (Ctx, Ch, To_String (AV.Pir_Type), "i16", True);
                     begin
                        Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i16"); Res.Align := 2;
                        Res.Reg := To_Unbounded_String (W16);
                        return Res;
                     end;
                  end if;
               end;
            elsif Subp_Low = "to_lower" or else Subp_Low = "to_upper" or else Subp_Low = "to_basic"
              or else Subp_Low = "to_iso_646"
            then
               Handled := True;
               declare
                  SE   : constant Node_Id := (if Subp_Low = "to_iso_646" then Formal_By_Name (Formals, "substitute") else Nil_Node_Id);
                  SubC : constant String := (if Node_Valid (SE) then To_String (Emit_Expr (Ctx, SE).Reg) else "32");
                  SP   : Unbounded_String;
                  SL   : Unbounded_String;
                  Buf  : Unbounded_String;
                  Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_lp");
                  Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_bd");
                  Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_dn");
                  Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ci");
                  Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cc");
                  Src  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp");
                  Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ch");
                  Dst  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dp");
                  Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cn");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (SL) & ", 1", "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Src & " = ptr_add.i64 " & To_String (SP) & ", " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i8 " & Src & ", align 1");
                  declare
                     Conv : Unbounded_String;
                  begin
                     if Subp_Low = "to_basic" then
                        Conv := To_Unbounded_String (Emit_To_Basic_Char (Ch));
                     elsif Subp_Low = "to_iso_646" then
                        declare
                           Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6ok");
                           Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6s");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i8 " & Ch & ", 127");
                           Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Ok & ", " & Ch & ", " & SubC);
                           Conv := To_Unbounded_String (Sel);
                        end;
                     else
                        Conv := To_Unbounded_String (Emit_Case_Char (Ch, Subp_Low = "to_upper"));
                     end if;
                     Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Idx);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & To_String (Conv) & ", " & Dst & ", align 1");
                  end;
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
                  return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, To_String (SL), "i64", "i32", False));
               end;
            elsif Subp_Low = "is_iso_646" then
               Handled := True;
               declare
                  SP, SL : Unbounded_String;
                  Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "i6_lp");
                  Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "i6_bd");
                  Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "i6_dn");
                  Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6i");
                  Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6c");
                  Src : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6p");
                  Ch  : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6b");
                  Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6o");
                  Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6n");
                  ResR : constant String := Pir_Emit.Next_Reg (Ctx.E, "i6r");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(1)");
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Src & " = ptr_add.i64 " & To_String (SP) & ", " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i8 " & Src & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i8 " & Ch & ", 127");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Ok & ", " & Lp & "(" & Nxt & "), " & Dn & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Dn, ResR & ": i8");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (ResR);
                  return Res;
               end;
            elsif Subp_Low = "is_string" then
               Handled := True;
               declare
                  SP, SL : Unbounded_String;
                  Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "is_lp");
                  Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "is_bd");
                  Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "is_dn");
                  Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "isi");
                  Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "isc");
                  Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "iso");
                  Src : constant String := Pir_Emit.Next_Reg (Ctx.E, "isp");
                  Ch  : constant String := Pir_Emit.Next_Reg (Ctx.E, "isw");
                  Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "isok");
                  Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "isn");
                  ResR : constant String := Pir_Emit.Next_Reg (Ctx.E, "isr");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(1)");
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = shl.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Src & " = ptr_add.i64 " & To_String (SP) & ", " & Off);
                  Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i16 " & Src & ", align 2");
                  Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i16 " & Ch & ", 255");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Ok & ", " & Lp & "(" & Nxt & "), " & Dn & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Dn, ResR & ": i8");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (ResR);
                  return Res;
               end;
            elsif Subp_Low = "to_string" then
               Handled := True;
               declare
                  SE   : constant Node_Id := Formal_By_Name (Formals, "substitute");
                  SubC : constant String := (if Node_Valid (SE) then To_String (Emit_Expr (Ctx, SE).Reg) else "32");
                  SP, SL, Buf : Unbounded_String;
                  Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ws_lp");
                  Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "ws_bd");
                  Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "ws_dn");
                  Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsi");
                  Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsc");
                  Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "wso");
                  Src : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsp");
                  W16 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsw");
                  Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsok");
                  C8  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ws8");
                  Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "wss");
                  Dst : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsd");
                  Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsn");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (SL) & ", 1", "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = shl.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Src & " = ptr_add.i64 " & To_String (SP) & ", " & Off);
                  Pir_Emit.Emit_Inst (Ctx.E, W16 & " = load.i16 " & Src & ", align 2");
                  Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i16 " & W16 & ", 255");
                  Pir_Emit.Emit_Inst (Ctx.E, C8  & " = trunc.i8 " & W16);
                  Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Ok & ", " & C8 & ", " & SubC);
                  Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Sel & ", " & Dst & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
                  return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, To_String (SL), "i64", "i32", False));
               end;
            elsif Subp_Low = "to_wide_string" then
               Handled := True;
               declare
                  SP, SL, Buf : Unbounded_String;
                  Byt : constant String := Pir_Emit.Next_Reg (Ctx.E, "twb");
                  Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "tw_lp");
                  Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "tw_bd");
                  Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "tw_dn");
                  Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "twi");
                  Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "twc");
                  Src : constant String := Pir_Emit.Next_Reg (Ctx.E, "twp");
                  C8  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tw8");
                  W16 : constant String := Pir_Emit.Next_Reg (Ctx.E, "tw16");
                  Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "two");
                  Dst : constant String := Pir_Emit.Next_Reg (Ctx.E, "twd");
                  Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "twn");
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "tw1");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Pir_Emit.Emit_Inst (Ctx.E, Byt & " = shl.i64 " & To_String (SL) & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Byt & ", 2", "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Src & " = ptr_add.i64 " & To_String (SP) & ", " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, C8  & " = load.i8 " & Src & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, W16 & " = zext.i16 " & C8);
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = shl.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Off);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & W16 & ", " & Dst & ", align 2");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
                  Res.Kind := EK_Slice; Res.Reg := Buf; Res.Ada_Type := Ret_T;
                  Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 2; Res.NDims := 1;
                  Res.First_Regs (1) := To_Unbounded_String (One64);
                  Res.Last_Regs (1)  := SL;
                  return Res;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 14. Ada.Strings.Fixed
      -- =====================================================================
      if Pkg_Path = "ada.strings.fixed" then
         if Subp_Low = """*""" then
            Handled := True;
            declare
               LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               RV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
               N64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False);
               Buf : Unbounded_String;
            begin
               if RV.Kind = EK_Scalar then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", N64 & ", 1", "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Buf) & ", " & To_String (RV.Reg) & ", " & N64 & ", align 1");
                  return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, N64, "i64", "i32", False));
               else
                  declare
                     SP  : Unbounded_String;
                     SL  : Unbounded_String;
                     Tot : constant String := Pir_Emit.Next_Reg (Ctx.E, "st");
                     Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "rp_lp");
                     Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "rp_bd");
                     Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "rp_dn");
                     Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "ri");
                     Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "rc");
                     Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "ro");
                     Dst : constant String := Pir_Emit.Next_Reg (Ctx.E, "rd");
                     Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "rn");
                  begin
                     Get_Str_Ptr_Len64 (Ctx, RV, SP, SL);
                     Pir_Emit.Emit_Inst (Ctx.E, Tot & " = mul.i64 " & N64 & ", " & To_String (SL));
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Tot & ", 1", "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                     Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                     Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & N64);
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                     Pir_Emit.Emit_Label (Ctx.E, Bd);
                     Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & To_String (SL));
                     Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Off);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (SP) & ", " & To_String (SL) & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                     Pir_Emit.Emit_Label (Ctx.E, Dn);
                     return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, Tot, "i64", "i32", False));
                  end;
               end if;
            end;
         elsif Subp_Low = "head" or else Subp_Low = "tail" then
            Handled := True;
            declare
               SV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               CV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "count"));
               PE  : constant Node_Id := Formal_By_Name (Formals, "pad");
               Pad : constant String := (if Node_Valid (PE) then To_String (Emit_Expr (Ctx, PE).Reg) else "32");
               SP  : Unbounded_String;
               SL  : Unbounded_String;
               C64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), False);
               Buf : Unbounded_String;
               CopyL : constant String := Pir_Emit.Next_Reg (Ctx.E, "cl");
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", C64 & ", 1", "ptr", Buf, Nounwind => True);
               Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Buf) & ", " & Pad & ", " & C64 & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, CopyL & " = min_s.i64 " & C64 & ", " & To_String (SL));
               if Subp_Low = "head" then
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (SP) & ", " & CopyL & ", align 1");
               else
                  declare
                     SOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "so");
                     DOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "do");
                     SP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp2");
                     DP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dp2");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, SOff & " = sub.i64 " & To_String (SL) & ", " & CopyL);
                     Pir_Emit.Emit_Inst (Ctx.E, DOff & " = sub.i64 " & C64 & ", " & CopyL);
                     Pir_Emit.Emit_Inst (Ctx.E, SP2  & " = ptr_add.i64 " & To_String (SP) & ", " & SOff);
                     Pir_Emit.Emit_Inst (Ctx.E, DP2  & " = ptr_add.i64 " & To_String (Buf) & ", " & DOff);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & SP2 & ", " & CopyL & ", align 1");
                  end;
               end if;
               return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, C64, "i64", "i32", False));
            end;
         elsif Subp_Low = "trim" then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               Side : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "side"));
               SP, SL, OutP, OutL : Unbounded_String;
               S32  : constant String := Emit_Int_Convert (Ctx, To_String (Side.Reg), To_String (Side.Pir_Type), "i32", True);
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Emit_Str_Trim (Ctx, To_String (SP), To_String (SL), S32, OutP, OutL);
               return Make_Str_Slice (Ctx, To_String (OutP), Emit_Int_Convert (Ctx, To_String (OutL), "i64", "i32", False));
            end;
         elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               PV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
               GE   : constant Node_Id := Formal_By_Name (Formals, "going");
               G32  : constant String :=
                 (if Node_Valid (GE) then
                    Emit_Int_Convert (Ctx, To_String (Emit_Expr (Ctx, GE).Reg), To_String (Emit_Expr (Ctx, GE).Pir_Type), "i32", True)
                  else "0");
               F64, L64, PP, PL : Unbounded_String;
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
               Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
               declare
                  SLen : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
               begin
                  Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Emit_Str_Index (Ctx, To_String (SV.Reg), To_String (F64), SLen, To_String (PP), To_String (PL), G32));
                  return Res;
               end;
            end;
         elsif Subp_Low = "count" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
            Handled := True;
            declare
               SV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               PV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
               SP, SL, PP, PL : Unbounded_String;
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
               Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
               Res.Reg := To_Unbounded_String (Emit_Str_Count (Ctx, To_String (SP), To_String (SL), To_String (PP), To_String (PL)));
               return Res;
            end;
         elsif Subp_Low = "move" then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               TL   : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "target"));
               DE   : constant Node_Id := Formal_By_Name (Formals, "drop");
               JE   : constant Node_Id := Formal_By_Name (Formals, "justify");
               PE   : constant Node_Id := Formal_By_Name (Formals, "pad");
               -- Truncation: 0=Left, 1=Right, 2=Error (default Error)
               D32  : constant String :=
                 (if Node_Valid (DE) then
                    Emit_Int_Convert (Ctx, To_String (Emit_Expr (Ctx, DE).Reg), To_String (Emit_Expr (Ctx, DE).Pir_Type), "i32", True)
                  else "2");
               -- Alignment: 0=Left, 1=Right, 2=Center (default Left)
               J32  : constant String :=
                 (if Node_Valid (JE) then
                    Emit_Int_Convert (Ctx, To_String (Emit_Expr (Ctx, JE).Reg), To_String (Emit_Expr (Ctx, JE).Pir_Type), "i32", True)
                  else "0");
               Pad  : constant String := (if Node_Valid (PE) then To_String (Emit_Expr (Ctx, PE).Reg) else "32");
               SP, SL, TP, TLen : Unbounded_String;
               Longer : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvgt");
               L_Long : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_lg");
               L_Fit  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_ft");
               L_Done : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_dn");
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Get_Str_Ptr_Len64 (Ctx, TL, TP, TLen);
               Pir_Emit.Emit_Inst (Ctx.E, Longer & " = cmp_gt_s.i64 " & To_String (SL) & ", " & To_String (TLen));
               Pir_Emit.Emit_Term (Ctx.E, "br " & Longer & ", " & L_Long & ", " & L_Fit);

               -- Case 1: SL > TLen (truncation required according to Drop)
               Pir_Emit.Emit_Label (Ctx.E, L_Long);
               declare
                  Diff   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvdf");
                  IsErr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mver");
                  IsDL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvdl");
                  IsJR   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvjr");
                  IsJL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvjl");
                  L_ChkE : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_ce");
                  L_CpL  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_cl");
                  Zero64 : constant String := Emit_Int_Const (Ctx, 0, "i64", "mvz");
                  ChkSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvcs");
                  ChkEn  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvce");
                  L_CLp  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_lp");
                  L_CBd  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_bd");
                  CI     : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvci");
                  CC     : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvcc");
                  CP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvcp");
                  CB     : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvcb");
                  NotP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvnp");
                  CN     : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvcn");
                  UseR   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvur");
                  UseR2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvur2");
                  SOff   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvso");
                  SP2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvsp2");
                  IsJC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvjc");
                  BadC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvbc");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Diff  & " = sub.i64 " & To_String (SL) & ", " & To_String (TLen));
                  Pir_Emit.Emit_Inst (Ctx.E, IsErr & " = cmp_eq.i32 " & D32 & ", 2");
                  Pir_Emit.Emit_Inst (Ctx.E, IsDL  & " = cmp_eq.i32 " & D32 & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, IsJL  & " = cmp_eq.i32 " & J32 & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, IsJR  & " = cmp_eq.i32 " & J32 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, IsJC  & " = cmp_eq.i32 " & J32 & ", 2");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & IsErr & ", " & L_ChkE & ", " & L_CpL);
                  -- Drop = Error: verify truncated chars are Pad (RM A.4.3(36))
                  Pir_Emit.Emit_Label (Ctx.E, L_ChkE);
                  Pir_Emit.Emit_Inst (Ctx.E, BadC & " = and.i8 " & IsErr & ", " & IsJC);
                  Emit_Check_Fail_If (Ctx, BadC, "@__ada_exc_length_error");
                  Pir_Emit.Emit_Inst (Ctx.E, ChkSt & " = select.i64 " & IsJL & ", " & To_String (TLen) & ", " & Zero64);
                  Pir_Emit.Emit_Inst (Ctx.E, ChkEn & " = select.i64 " & IsJL & ", " & To_String (SL) & ", " & Diff);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_CLp & "(" & ChkSt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, L_CLp, CI & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, CC & " = cmp_lt_s.i64 " & CI & ", " & ChkEn);
                  Pir_Emit.Emit_Term (Ctx.E, "br " & CC & ", " & L_CBd & ", " & L_CpL);
                  Pir_Emit.Emit_Label (Ctx.E, L_CBd);
                  Pir_Emit.Emit_Inst (Ctx.E, CP   & " = ptr_add.i64 " & To_String (SP) & ", " & CI);
                  Pir_Emit.Emit_Inst (Ctx.E, CB   & " = load.i8 " & CP & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, NotP & " = cmp_ne.i8 " & CB & ", " & Pad);
                  Emit_Check_Fail_If (Ctx, NotP, "@__ada_exc_length_error");
                  Pir_Emit.Emit_Inst (Ctx.E, CN & " = add.i64 " & CI & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_CLp & "(" & CN & ")");

                  Pir_Emit.Emit_Label (Ctx.E, L_CpL);
                  -- Copy rightmost TLen chars if Drop=Left or (Drop=Error and Justify=Right)
                  Pir_Emit.Emit_Inst (Ctx.E, UseR  & " = and.i8 " & IsErr & ", " & IsJR);
                  Pir_Emit.Emit_Inst (Ctx.E, UseR2 & " = or.i8 " & IsDL & ", " & UseR);
                  Pir_Emit.Emit_Inst (Ctx.E, SOff  & " = select.i64 " & UseR2 & ", " & Diff & ", " & Zero64);
                  Pir_Emit.Emit_Inst (Ctx.E, SP2   & " = ptr_add.i64 " & To_String (SP) & ", " & SOff);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (TP) & ", " & SP2 & ", " & To_String (TLen) & ", align 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
               end;

               -- Case 2: SL <= TLen (pad and justify)
               Pir_Emit.Emit_Label (Ctx.E, L_Fit);
               declare
                  PadL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvpl");
                  Half   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvhf");
                  Zero64 : constant String := Emit_Int_Const (Ctx, 0, "i64", "mvz2");
                  IsJR   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvfr");
                  IsJC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvfc");
                  Off1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvo1");
                  DOff   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvdo");
                  DP2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvdp2");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (TP) & ", " & Pad & ", " & To_String (TLen) & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, PadL & " = sub.i64 " & To_String (TLen) & ", " & To_String (SL));
                  Pir_Emit.Emit_Inst (Ctx.E, Half & " = shr.i64 " & PadL & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, IsJR & " = cmp_eq.i32 " & J32 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, IsJC & " = cmp_eq.i32 " & J32 & ", 2");
                  Pir_Emit.Emit_Inst (Ctx.E, Off1 & " = select.i64 " & IsJR & ", " & PadL & ", " & Zero64);
                  Pir_Emit.Emit_Inst (Ctx.E, DOff & " = select.i64 " & IsJC & ", " & Half & ", " & Off1);
                  Pir_Emit.Emit_Inst (Ctx.E, DP2  & " = ptr_add.i64 " & To_String (TP) & ", " & DOff);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & To_String (SP) & ", " & To_String (SL) & ", align 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
               end;

               Pir_Emit.Emit_Label (Ctx.E, L_Done);
               return Res;
            end;
         end if;
      end if;

      -- =====================================================================
      -- 15. Ada.Strings.Unbounded (Record layout: { _tag(0), Data(8), Len(16), Cap(20) })
      -- =====================================================================
      if Pkg_Path = "ada.strings.unbounded" then
         declare
            -- Offsets in Unbounded_String: 0: _tag(ptr), 8: Data(i64/ptr), 16: Len(i32), 20: Cap(i32)
            procedure Load_US (US_Ptr : String; Data_P : out Unbounded_String; Len32 : out Unbounded_String) is
               DP_A : constant String := Pir_Emit.Next_Reg (Ctx.E, "uda");
               LP_A : constant String := Pir_Emit.Next_Reg (Ctx.E, "ula");
               DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ud");
               LP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ul");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, DP_A & " = ptr_add.i64 " & US_Ptr & ", 8");
               Pir_Emit.Emit_Inst (Ctx.E, LP_A & " = ptr_add.i64 " & US_Ptr & ", 16");
               Pir_Emit.Emit_Inst (Ctx.E, DP   & " = load.ptr " & DP_A & ", align 8");
               Pir_Emit.Emit_Inst (Ctx.E, LP   & " = load.i32 " & LP_A & ", align 4");
               Data_P := To_Unbounded_String (DP);
               Len32  := To_Unbounded_String (LP);
            end Load_US;

            procedure Store_US (US_Ptr, Data_P, Len32, Cap32 : String) is
               DP_A : constant String := Pir_Emit.Next_Reg (Ctx.E, "uda");
               LP_A : constant String := Pir_Emit.Next_Reg (Ctx.E, "ula");
               CP_A : constant String := Pir_Emit.Next_Reg (Ctx.E, "uca");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, DP_A & " = ptr_add.i64 " & US_Ptr & ", 8");
               Pir_Emit.Emit_Inst (Ctx.E, LP_A & " = ptr_add.i64 " & US_Ptr & ", 16");
               Pir_Emit.Emit_Inst (Ctx.E, CP_A & " = ptr_add.i64 " & US_Ptr & ", 20");
               Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & Data_P & ", " & DP_A & ", align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & Len32 & ", " & LP_A & ", align 4");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & Cap32 & ", " & CP_A & ", align 4");
            end Store_US;

            procedure Extract_US_Arg (AV : Expr_Val; DP, L64 : out Unbounded_String) is
            begin
               if AV.Kind = EK_Scalar then
                  declare
                     ChA : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucc");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, ChA & " = alloca i8, align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & To_String (AV.Reg) & ", " & ChA & ", align 1");
                     DP  := To_Unbounded_String (ChA);
                     L64 := To_Unbounded_String ("1");
                  end;
               elsif AV.Kind = EK_Slice or else (Node_Valid (AV.Ada_Type) and then Is_Array (AV.Ada_Type)) then
                  Get_Str_Ptr_Len64 (Ctx, AV, DP, L64);
               else
                  declare
                     L32 : Unbounded_String;
                  begin
                     Load_US (To_String (AV.Reg), DP, L32);
                     L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (L32), "i32", False));
                  end;
               end if;
            end Extract_US_Arg;

            function Alloc_New_US (Data_P, Len64 : String) return Expr_Val is
               RTI   : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               Sz    : constant Natural := Natural'Max (24, RTI.Byte_Size);
               Tmp   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usn");
               Len32 : constant String := Emit_Int_Convert (Ctx, Len64, "i64", "i32", False);
               OutV  : Expr_Val;
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca [" & Pir_Emit.Img (Sz) & " x i8], align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "memset " & Tmp & ", 0, " & Pir_Emit.Img (Sz) & ", align 8");
               if Node_Valid (Ret_T) and then Is_Tagged (Ret_T) then
                  declare
                     Tag_Sym : constant String := Ensure_Tag_Descriptor (Ctx, Ret_T);
                     Tag_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "utag");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = addr " & Tag_Sym);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & Tag_R & ", " & Tmp & ", align 8");
                  end;
               end if;
               Store_US (Tmp, Data_P, Len32, Len32);
               OutV.Kind := EK_Addr; OutV.Ada_Type := Ret_T; OutV.Pir_Type := To_Unbounded_String ("ptr"); OutV.Align := 8;
               OutV.Reg := To_Unbounded_String (Tmp);
               return OutV;
            end Alloc_New_US;
         begin
            if Subp_Low = "length" then
               Handled := True;
               declare
                  SV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  DP : Unbounded_String;
                  LP : Unbounded_String;
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  Res.Reg := LP;
                  return Res;
               end;
            elsif Subp_Low = "to_string" then
               Handled := True;
               declare
                  SV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  DP : Unbounded_String;
                  LP : Unbounded_String;
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  return Make_Str_Slice (Ctx, To_String (DP), To_String (LP));
               end;
            elsif Subp_Low = "to_unbounded_string" then
               Handled := True;
               declare
                  AE   : constant Node_Id := Effective_Actual (Formals.Element (1));
                  AV   : constant Expr_Val := Emit_Expr (Ctx, AE);
                  Mem  : Unbounded_String;
               begin
                  if AV.Kind = EK_Scalar then
                     declare
                        L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", L64, "ptr", Mem, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Mem) & ", 32, " & L64 & ", align 1");
                        return Alloc_New_US (To_String (Mem), L64);
                     end;
                  else
                     declare
                        SP, SL : Unbounded_String;
                     begin
                        Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", To_String (SL), "ptr", Mem, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (SP) & ", " & To_String (SL) & ", align 1");
                        return Alloc_New_US (To_String (Mem), To_String (SL));
                     end;
                  end if;
               end;
            elsif Subp_Low = "append" then
               Handled := True;
               declare
                  SLV  : constant Expr_Val := Emit_LValue (Ctx, Effective_Actual (Formals.Element (1)));
                  NV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  OD, OL32, ND, NL64 : Unbounded_String;
               begin
                  Load_US (To_String (SLV.Reg), OD, OL32);
                  Extract_US_Arg (NV, ND, NL64);
                  declare
                     OL64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (OL32), "i32", False);
                     Tot   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ut");
                     Tot32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ut3");
                     Mem   : Unbounded_String;
                     Dst2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ud2");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & OL64 & ", " & To_String (NL64));
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Tot, "ptr", Mem, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (OD) & ", " & OL64 & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Dst2 & " = ptr_add.i64 " & To_String (Mem) & ", " & OL64);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst2 & ", " & To_String (ND) & ", " & To_String (NL64) & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Tot32 & " = trunc.i32 " & Tot);
                     Store_US (To_String (SLV.Reg), To_String (Mem), Tot32, Tot32);
                     return Res;
                  end;
               end;
            elsif Subp_Low = """&""" then
               Handled := True;
               declare
                  LV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  LP, LL64, RP, RL64 : Unbounded_String;
                  Tot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uct");
                  Mem  : Unbounded_String;
                  Dst2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucd2");
               begin
                  Extract_US_Arg (LV, LP, LL64);
                  Extract_US_Arg (RV, RP, RL64);
                  Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & To_String (LL64) & ", " & To_String (RL64));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Tot, "ptr", Mem, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (LP) & ", " & To_String (LL64) & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Dst2 & " = ptr_add.i64 " & To_String (Mem) & ", " & To_String (LL64));
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst2 & ", " & To_String (RP) & ", " & To_String (RL64) & ", align 1");
                  return Alloc_New_US (To_String (Mem), Tot);
               end;
            elsif Subp_Low = """=""" or else Subp_Low = """<""" or else Subp_Low = """<="""
              or else Subp_Low = """>""" or else Subp_Low = """>="""
            then
               Handled := True;
               declare
                  LV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  LP, LL64, RP, RL64 : Unbounded_String;
               begin
                  Extract_US_Arg (LV, LP, LL64);
                  Extract_US_Arg (RV, RP, RL64);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (Emit_Str_Compare (Ctx, To_String (LP), To_String (LL64), To_String (RP), To_String (RL64), Subp_Low));
                  return Res;
               end;
            elsif Subp_Low = "element" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  IV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  DP, LP : Unbounded_String;
                  I64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), False);
                  L64  : Unbounded_String;
                  Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "eb1");
                  Bad2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "eb2");
                  Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eb");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eo");
                  CP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ecp");
                  Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ech");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = cmp_lt_s.i64 " & I64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = cmp_gt_s.i64 " & I64 & ", " & To_String (L64));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad1 & ", " & Bad2);
                  Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, CP  & " = ptr_add.i64 " & To_String (DP) & ", " & Off);
                  Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i8 " & CP & ", align 1");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Char_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (Ch);
                  return Res;
               end;
            elsif Subp_Low = "replace_element" then
               Handled := True;
               declare
                  SLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "source"));
                  IV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "index"));
                  BV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "by"));
                  DP, LP : Unbounded_String;
                  I64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), False);
                  L64  : Unbounded_String;
                  Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "reb1");
                  Bad2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "reb2");
                  Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "reb");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "reo");
                  CP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "recp");
               begin
                  Load_US (To_String (SLV.Reg), DP, LP);
                  L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = cmp_lt_s.i64 " & I64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = cmp_gt_s.i64 " & I64 & ", " & To_String (L64));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad1 & ", " & Bad2);
                  Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, CP  & " = ptr_add.i64 " & To_String (DP) & ", " & Off);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & To_String (BV.Reg) & ", " & CP & ", align 1");
                  return Res;
               end;
            elsif Subp_Low = "slice" then
               Handled := True;
               declare
                  SV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  HV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (3)));
                  DP, LP : Unbounded_String;
                  L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False);
                  H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (HV.Reg), To_String (HV.Pir_Type), False);
                  Len64 : Unbounded_String;
                  Lp1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "slp1");
                  BadL : constant String := Pir_Emit.Next_Reg (Ctx.E, "slbl");
                  NonE : constant String := Pir_Emit.Next_Reg (Ctx.E, "slne");
                  Lo1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sll1");
                  HiO  : constant String := Pir_Emit.Next_Reg (Ctx.E, "slho");
                  BadR : constant String := Pir_Emit.Next_Reg (Ctx.E, "slbr");
                  BadN : constant String := Pir_Emit.Next_Reg (Ctx.E, "slbn");
                  Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "slbd");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "so");
                  SP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp2");
                  Str_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.String_Decl else Nil_Node_Id);
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  Len64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
                  -- RM A.4.5(43): Index_Error if Low > Len + 1 or (Low <= High and (Low < 1 or High > Len))
                  Pir_Emit.Emit_Inst (Ctx.E, Lp1  & " = add.i64 " & To_String (Len64) & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, BadL & " = cmp_gt_s.i64 " & L64 & ", " & Lp1);
                  Pir_Emit.Emit_Inst (Ctx.E, NonE & " = cmp_le_s.i64 " & L64 & ", " & H64);
                  Pir_Emit.Emit_Inst (Ctx.E, Lo1  & " = cmp_lt_s.i64 " & L64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, HiO  & " = cmp_gt_s.i64 " & H64 & ", " & To_String (Len64));
                  Pir_Emit.Emit_Inst (Ctx.E, BadR & " = or.i8 " & Lo1 & ", " & HiO);
                  Pir_Emit.Emit_Inst (Ctx.E, BadN & " = and.i8 " & NonE & ", " & BadR);
                  Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & BadL & ", " & BadN);
                  Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & L64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, SP2 & " = ptr_add.i64 " & To_String (DP) & ", " & Off);
                  -- Preserve exact Low .. High bounds!
                  Res.Kind           := EK_Slice;
                  Res.Reg            := To_Unbounded_String (SP2);
                  Res.Ada_Type       := Str_T;
                  Res.Pir_Type       := To_Unbounded_String ("ptr");
                  Res.Align          := 1;
                  Res.NDims          := 1;
                  Res.First_Regs (1) := To_Unbounded_String (L64);
                  Res.Last_Regs (1)  := To_Unbounded_String (H64);
                  return Res;
               end;
            elsif Subp_Low = "head" or else Subp_Low = "tail" then
               Handled := True;
               declare
                  SE   : constant Node_Id := Formal_By_Name (Formals, "source");
                  CV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "count"));
                  PE   : constant Node_Id := Formal_By_Name (Formals, "pad");
                  Pad  : constant String := (if Node_Valid (PE) then To_String (Emit_Expr (Ctx, PE).Reg) else "32");
                  C64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), False);
                  SV   : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  DP, LP : Unbounded_String;
                  Mem  : Unbounded_String;
                  CopyL : constant String := Pir_Emit.Next_Reg (Ctx.E, "uht");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", C64, "ptr", Mem, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Mem) & ", " & Pad & ", " & C64 & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, CopyL & " = min_s.i64 " & C64 & ", " & SL64);
                     if Subp_Low = "head" then
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (DP) & ", " & CopyL & ", align 1");
                     else
                        declare
                           SOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "uso");
                           DOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "udo");
                           SP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usp2");
                           DP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "udp2");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, SOff & " = sub.i64 " & SL64 & ", " & CopyL);
                           Pir_Emit.Emit_Inst (Ctx.E, DOff & " = sub.i64 " & C64 & ", " & CopyL);
                           Pir_Emit.Emit_Inst (Ctx.E, SP2  & " = ptr_add.i64 " & To_String (DP) & ", " & SOff);
                           Pir_Emit.Emit_Inst (Ctx.E, DP2  & " = ptr_add.i64 " & To_String (Mem) & ", " & DOff);
                           Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & SP2 & ", " & CopyL & ", align 1");
                        end;
                     end if;
                     if Is_Func then
                        return Alloc_New_US (To_String (Mem), C64);
                     else
                        declare
                           C32 : constant String := Emit_Int_Convert (Ctx, C64, "i64", "i32", False);
                        begin
                           Store_US (To_String (SV.Reg), To_String (Mem), C32, C32);
                           return Res;
                        end;
                     end if;
                  end;
               end;
            elsif Subp_Low = "trim" and then Node_Valid (Formal_By_Name (Formals, "side")) then
               Handled := True;
               declare
                  SE   : constant Node_Id := Formal_By_Name (Formals, "source");
                  Side : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "side"));
                  SV   : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  DP, LP, OutP, OutL, Mem : Unbounded_String;
                  S32  : constant String := Emit_Int_Convert (Ctx, To_String (Side.Reg), To_String (Side.Pir_Type), "i32", True);
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Str_Trim (Ctx, To_String (DP), SL64, S32, OutP, OutL);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", To_String (OutL), "ptr", Mem, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (OutP) & ", " & To_String (OutL) & ", align 1");
                     if Is_Func then
                        return Alloc_New_US (To_String (Mem), To_String (OutL));
                     else
                        declare
                           L32 : constant String := Emit_Int_Convert (Ctx, To_String (OutL), "i64", "i32", False);
                        begin
                           Store_US (To_String (SV.Reg), To_String (Mem), L32, L32);
                           return Res;
                        end;
                     end if;
                  end;
               end;
            elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  PV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
                  GE   : constant Node_Id := Formal_By_Name (Formals, "going");
                  G32  : constant String :=
                    (if Node_Valid (GE) then
                       Emit_Int_Convert (Ctx, To_String (Emit_Expr (Ctx, GE).Reg), To_String (Emit_Expr (Ctx, GE).Pir_Type), "i32", True)
                     else "0");
                  DP, LP, PP, PL : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "ui1");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index (Ctx, To_String (DP), One64, SL64, To_String (PP), To_String (PL), G32));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "count" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
               Handled := True;
               declare
                  SV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  PV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
                  DP, LP, PP, PL : Unbounded_String;
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Count (Ctx, To_String (DP), SL64, To_String (PP), To_String (PL)));
                     return Res;
                  end;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 15b. Ada.Strings.Bounded.Generic_Bounded_Length ({ Len: i32 @0, Data: [Max x i8] @4 })
      -- =====================================================================
      if Pkg_Path = "ada.strings.bounded.generic_bounded_length" then
         declare
            procedure Load_BS (BS_Ptr : String; Data_P : out Unbounded_String; Len32 : out Unbounded_String) is
               LP : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsl");
               DP : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsd");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, LP & " = load.i32 " & BS_Ptr & ", align 4");
               Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & BS_Ptr & ", 4");
               Data_P := To_Unbounded_String (DP);
               Len32  := To_Unbounded_String (LP);
            end Load_BS;

            procedure Extract_BS_Arg (AV : Expr_Val; DP, L64 : out Unbounded_String) is
            begin
               if AV.Kind = EK_Scalar then
                  declare
                     ChA : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsc");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, ChA & " = alloca i8, align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & To_String (AV.Reg) & ", " & ChA & ", align 1");
                     DP  := To_Unbounded_String (ChA);
                     L64 := To_Unbounded_String ("1");
                  end;
               elsif AV.Kind = EK_Slice or else (Node_Valid (AV.Ada_Type) and then Is_Array (AV.Ada_Type)) then
                  Get_Str_Ptr_Len64 (Ctx, AV, DP, L64);
               else
                  declare
                     L32 : Unbounded_String;
                  begin
                     Load_BS (To_String (AV.Reg), DP, L32);
                     L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (L32), "i32", False));
                  end;
               end if;
            end Extract_BS_Arg;

            procedure Store_BS_With_Drop
              (Dst_Ptr : String;
               Max_Len : Natural;
               Src_P   : String;
               Src_L64 : String;
               Drop32  : String)
            is
               Max64 : constant String := Emit_Int_Const (Ctx, Integer_64 (Max_Len), "i64", "bsm");
               Zero64 : constant String := Emit_Int_Const (Ctx, 0, "i64", "bsz");
               Over  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bso");
               IsErr : constant String := Pir_Emit.Next_Reg (Ctx.E, "bse");
               IsDL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsdl");
               Bad   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb");
               CopyL : constant String := Pir_Emit.Next_Reg (Ctx.E, "bscl");
               Diff  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsdf");
               DoL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsdo");
               SOff  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsso");
               SP2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bssp");
               DP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsdp");
               CL32  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsc3");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Over  & " = cmp_gt_s.i64 " & Src_L64 & ", " & Max64);
               Pir_Emit.Emit_Inst (Ctx.E, IsErr & " = cmp_eq.i32 " & Drop32 & ", 2");
               Pir_Emit.Emit_Inst (Ctx.E, Bad   & " = and.i8 " & Over & ", " & IsErr);
               Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_length_error");
               Pir_Emit.Emit_Inst (Ctx.E, CopyL & " = min_s.i64 " & Src_L64 & ", " & Max64);
               Pir_Emit.Emit_Inst (Ctx.E, IsDL  & " = cmp_eq.i32 " & Drop32 & ", 0");
               Pir_Emit.Emit_Inst (Ctx.E, DoL   & " = and.i8 " & Over & ", " & IsDL);
               Pir_Emit.Emit_Inst (Ctx.E, Diff  & " = sub.i64 " & Src_L64 & ", " & Max64);
               Pir_Emit.Emit_Inst (Ctx.E, SOff  & " = select.i64 " & DoL & ", " & Diff & ", " & Zero64);
               Pir_Emit.Emit_Inst (Ctx.E, SP2   & " = ptr_add.i64 " & Src_P & ", " & SOff);
               Pir_Emit.Emit_Inst (Ctx.E, DP    & " = ptr_add.i64 " & Dst_Ptr & ", 4");
               Pir_Emit.Emit_Inst (Ctx.E, CL32  & " = trunc.i32 " & CopyL);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & CL32 & ", " & Dst_Ptr & ", align 4");
               Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP & ", " & SP2 & ", " & CopyL & ", align 1");
            end Store_BS_With_Drop;

            function Eval_Drop32 return String is
               DE : constant Node_Id := Formal_By_Name (Formals, "drop");
            begin
               if Node_Valid (DE) then
                  declare
                     DV : constant Expr_Val := Emit_Expr (Ctx, DE);
                  begin
                     return Emit_Int_Convert (Ctx, To_String (DV.Reg), To_String (DV.Pir_Type), "i32", True);
                  end;
               end if;
               return "2"; -- Ada.Strings.Error
            end Eval_Drop32;

            function Alloc_BS_Ret (Out_Max : out Natural) return String is
               RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               Sz  : constant Natural := Natural'Max (4, RTI.Byte_Size);
               Tmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsr");
            begin
               Out_Max := Sz - 4;
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca [" & Pir_Emit.Img (Sz) & " x i8], align 4");
               Pir_Emit.Emit_Inst (Ctx.E, "memset " & Tmp & ", 0, " & Pir_Emit.Img (Sz) & ", align 4");
               return Tmp;
            end Alloc_BS_Ret;
         begin
            if Subp_Low = "length" then
               Handled := True;
               declare
                  SV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  DP, LP : Unbounded_String;
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  Res.Reg := LP;
                  return Res;
               end;
            elsif Subp_Low = "to_string" then
               Handled := True;
               declare
                  SV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  DP, LP, Buf : Unbounded_String;
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", L64 & ", 1", "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (DP) & ", " & L64 & ", align 1");
                     return Make_Str_Slice (Ctx, To_String (Buf), To_String (LP));
                  end;
               end;
            elsif Subp_Low = "to_bounded_string" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  D32  : constant String := Eval_Drop32;
                  SP, SL : Unbounded_String;
                  MaxL : Natural;
                  Tmp  : constant String := Alloc_BS_Ret (MaxL);
               begin
                  Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
                  Store_BS_With_Drop (Tmp, MaxL, To_String (SP), To_String (SL), D32);
                  Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Tmp);
                  return Res;
               end;
            elsif Subp_Low = "append" or else Subp_Low = """&""" then
               Handled := True;
               declare
                  D32  : constant String := (if Subp_Low = "append" then Eval_Drop32 else "2");
                  LV   : constant Expr_Val :=
                    (if Is_Func then Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)))
                     else Emit_LValue (Ctx, Effective_Actual (Formals.Element (1))));
                  RV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  LP, LL64, RP, RL64, Buf : Unbounded_String;
                  Tot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bst");
                  Dst2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsd2");
               begin
                  Extract_BS_Arg (LV, LP, LL64);
                  Extract_BS_Arg (RV, RP, RL64);
                  Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & To_String (LL64) & ", " & To_String (RL64));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Tot & ", 1", "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (LP) & ", " & To_String (LL64) & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Dst2 & " = ptr_add.i64 " & To_String (Buf) & ", " & To_String (LL64));
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst2 & ", " & To_String (RP) & ", " & To_String (RL64) & ", align 1");
                  if Is_Func then
                     declare
                        MaxL : Natural;
                        Tmp  : constant String := Alloc_BS_Ret (MaxL);
                     begin
                        Store_BS_With_Drop (Tmp, MaxL, To_String (Buf), Tot, D32);
                        Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 4;
                        Res.Reg := To_Unbounded_String (Tmp);
                        return Res;
                     end;
                  else
                     declare
                        LTI  : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                        MaxL : constant Natural := Natural'Max (4, LTI.Byte_Size) - 4;
                     begin
                        Store_BS_With_Drop (To_String (LV.Reg), MaxL, To_String (Buf), Tot, D32);
                        return Res;
                     end;
                  end if;
               end;
            elsif Subp_Low = """=""" or else Subp_Low = """<""" or else Subp_Low = """<="""
              or else Subp_Low = """>""" or else Subp_Low = """>="""
            then
               Handled := True;
               declare
                  LV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  LP, LL64, RP, RL64 : Unbounded_String;
               begin
                  Extract_BS_Arg (LV, LP, LL64);
                  Extract_BS_Arg (RV, RP, RL64);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (Emit_Str_Compare (Ctx, To_String (LP), To_String (LL64), To_String (RP), To_String (RL64), Subp_Low));
                  return Res;
               end;
            elsif Subp_Low = "element" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  IV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  DP, LP : Unbounded_String;
                  I64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), False);
                  Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "beb1");
                  Bad2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "beb2");
                  Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "beb");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "beo");
                  CP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "becp");
                  Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bech");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = cmp_lt_s.i64 " & I64 & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = cmp_gt_s.i64 " & I64 & ", " & L64);
                     Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad1 & ", " & Bad2);
                     Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                     Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, CP  & " = ptr_add.i64 " & To_String (DP) & ", " & Off);
                     Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i8 " & CP & ", align 1");
                     Res.Kind := EK_Scalar; Res.Ada_Type := Char_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Ch);
                     return Res;
                  end;
               end;
            elsif Subp_Low = "replace_element" then
               Handled := True;
               declare
                  SLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "source"));
                  IV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "index"));
                  BV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "by"));
                  DP, LP : Unbounded_String;
                  I64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), False);
                  Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "breb1");
                  Bad2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "breb2");
                  Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "breb");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "breo");
                  CP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "brep");
               begin
                  Load_BS (To_String (SLV.Reg), DP, LP);
                  declare
                     L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = cmp_lt_s.i64 " & I64 & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = cmp_gt_s.i64 " & I64 & ", " & L64);
                     Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad1 & ", " & Bad2);
                     Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                     Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, CP  & " = ptr_add.i64 " & To_String (DP) & ", " & Off);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & To_String (BV.Reg) & ", " & CP & ", align 1");
                     return Res;
                  end;
               end;
            elsif Subp_Low = "slice" then
               Handled := True;
               declare
                  SV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  HV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (3)));
                  DP, LP, Buf : Unbounded_String;
                  L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False);
                  H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (HV.Reg), To_String (HV.Pir_Type), False);
                  Lp1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslp1");
                  BadL : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslbl");
                  NonE : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslne");
                  Lo1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsll1");
                  HiO  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslho");
                  BadR : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslbr");
                  BadN : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslbn");
                  Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslbd");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bso");
                  SP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsp2");
                  Str_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.String_Decl else Nil_Node_Id);
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     Len64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                     SLen  : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, L64, H64);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Lp1  & " = add.i64 " & Len64 & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, BadL & " = cmp_gt_s.i64 " & L64 & ", " & Lp1);
                     Pir_Emit.Emit_Inst (Ctx.E, NonE & " = cmp_le_s.i64 " & L64 & ", " & H64);
                     Pir_Emit.Emit_Inst (Ctx.E, Lo1  & " = cmp_lt_s.i64 " & L64 & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, HiO  & " = cmp_gt_s.i64 " & H64 & ", " & Len64);
                     Pir_Emit.Emit_Inst (Ctx.E, BadR & " = or.i8 " & Lo1 & ", " & HiO);
                     Pir_Emit.Emit_Inst (Ctx.E, BadN & " = and.i8 " & NonE & ", " & BadR);
                     Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & BadL & ", " & BadN);
                     Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                     Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & L64 & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, SP2 & " = ptr_add.i64 " & To_String (DP) & ", " & Off);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", SLen & ", 1", "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & SP2 & ", " & SLen & ", align 1");
                     Res.Kind := EK_Slice; Res.Reg := Buf; Res.Ada_Type := Str_T;
                     Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 1; Res.NDims := 1;
                     Res.First_Regs (1) := To_Unbounded_String (L64);
                     Res.Last_Regs (1)  := To_Unbounded_String (H64);
                     return Res;
                  end;
               end;
            elsif Subp_Low = "head" or else Subp_Low = "tail" then
               Handled := True;
               declare
                  SE   : constant Node_Id := Formal_By_Name (Formals, "source");
                  CV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "count"));
                  PE   : constant Node_Id := Formal_By_Name (Formals, "pad");
                  Pad  : constant String := (if Node_Valid (PE) then To_String (Emit_Expr (Ctx, PE).Reg) else "32");
                  D32  : constant String := Eval_Drop32;
                  C64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), False);
                  SV   : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  DP, LP, Buf : Unbounded_String;
                  CopyL : constant String := Pir_Emit.Next_Reg (Ctx.E, "bht");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", C64 & ", 1", "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Buf) & ", " & Pad & ", " & C64 & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, CopyL & " = min_s.i64 " & C64 & ", " & SL64);
                     if Subp_Low = "head" then
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (DP) & ", " & CopyL & ", align 1");
                     else
                        declare
                           SOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "bso");
                           DOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "bdo");
                           SP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsp2");
                           DP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bdp2");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, SOff & " = sub.i64 " & SL64 & ", " & CopyL);
                           Pir_Emit.Emit_Inst (Ctx.E, DOff & " = sub.i64 " & C64 & ", " & CopyL);
                           Pir_Emit.Emit_Inst (Ctx.E, SP2  & " = ptr_add.i64 " & To_String (DP) & ", " & SOff);
                           Pir_Emit.Emit_Inst (Ctx.E, DP2  & " = ptr_add.i64 " & To_String (Buf) & ", " & DOff);
                           Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & SP2 & ", " & CopyL & ", align 1");
                        end;
                     end if;
                     if Is_Func then
                        declare
                           MaxL : Natural;
                           Tmp  : constant String := Alloc_BS_Ret (MaxL);
                        begin
                           Store_BS_With_Drop (Tmp, MaxL, To_String (Buf), C64, D32);
                           Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 4;
                           Res.Reg := To_Unbounded_String (Tmp);
                           return Res;
                        end;
                     else
                        declare
                           LTI  : constant Type_Info := Get_Type_Info (Ctx, SV.Ada_Type);
                           MaxL : constant Natural := Natural'Max (4, LTI.Byte_Size) - 4;
                        begin
                           Store_BS_With_Drop (To_String (SV.Reg), MaxL, To_String (Buf), C64, D32);
                           return Res;
                        end;
                     end if;
                  end;
               end;
            elsif Subp_Low = "trim" and then Node_Valid (Formal_By_Name (Formals, "side")) then
               Handled := True;
               declare
                  SE   : constant Node_Id := Formal_By_Name (Formals, "source");
                  Side : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "side"));
                  SV   : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  DP, LP, OutP, OutL, Buf : Unbounded_String;
                  S32  : constant String := Emit_Int_Convert (Ctx, To_String (Side.Reg), To_String (Side.Pir_Type), "i32", True);
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Str_Trim (Ctx, To_String (DP), SL64, S32, OutP, OutL);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", To_String (OutL) & ", 1", "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (OutP) & ", " & To_String (OutL) & ", align 1");
                     if Is_Func then
                        declare
                           MaxL : Natural;
                           Tmp  : constant String := Alloc_BS_Ret (MaxL);
                        begin
                           Store_BS_With_Drop (Tmp, MaxL, To_String (Buf), To_String (OutL), "2");
                           Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 4;
                           Res.Reg := To_Unbounded_String (Tmp);
                           return Res;
                        end;
                     else
                        declare
                           LTI  : constant Type_Info := Get_Type_Info (Ctx, SV.Ada_Type);
                           MaxL : constant Natural := Natural'Max (4, LTI.Byte_Size) - 4;
                        begin
                           Store_BS_With_Drop (To_String (SV.Reg), MaxL, To_String (Buf), To_String (OutL), "2");
                           return Res;
                        end;
                     end if;
                  end;
               end;
            elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
               Handled := True;
               declare
                  SV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  PV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
                  GE  : constant Node_Id := Formal_By_Name (Formals, "going");
                  G32 : constant String :=
                    (if Node_Valid (GE) then
                       Emit_Int_Convert (Ctx, To_String (Emit_Expr (Ctx, GE).Reg), To_String (Emit_Expr (Ctx, GE).Pir_Type), "i32", True)
                     else "0");
                  DP, LP, PP, PL : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "bi1");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index (Ctx, To_String (DP), One64, SL64, To_String (PP), To_String (PL), G32));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "count" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
               Handled := True;
               declare
                  SV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  PV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
                  DP, LP, PP, PL : Unbounded_String;
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Count (Ctx, To_String (DP), SL64, To_String (PP), To_String (PL)));
                     return Res;
                  end;
               end;
            elsif Subp_Low = """*""" or else Subp_Low = "replicate" then
               Handled := True;
               declare
                  D32  : constant String := (if Subp_Low = "replicate" then Eval_Drop32 else "2");
                  NV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  N64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (NV.Reg), To_String (NV.Pir_Type), False);
                  RP, RL64, Buf : Unbounded_String;
                  Tot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "brt");
                  Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "br_lp");
                  Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "br_bd");
                  Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "br_dn");
                  Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bri");
                  Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "brc");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bro");
                  Dst  : constant String := Pir_Emit.Next_Reg (Ctx.E, "brd");
                  Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "brn");
                  MaxL : Natural;
                  Tmp  : constant String := Alloc_BS_Ret (MaxL);
               begin
                  Extract_BS_Arg (RV, RP, RL64);
                  Pir_Emit.Emit_Inst (Ctx.E, Tot & " = mul.i64 " & N64 & ", " & To_String (RL64));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Tot & ", 1", "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & N64);
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & To_String (RL64));
                  Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Off);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (RP) & ", " & To_String (RL64) & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
                  Store_BS_With_Drop (Tmp, MaxL, To_String (Buf), Tot, D32);
                  Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Tmp);
                  return Res;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 15c. Ada.Strings.Maps (Character_Set: [256 x i8], Character_Mapping: [256 x i8])
      -- =====================================================================
      if Pkg_Path = "ada.strings.maps" then
         if Subp_Low = "to_set" then
            Handled := True;
            declare
               AV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               ATI : constant Type_Info := Get_Type_Info (Ctx, AV.Ada_Type);
               OutS : constant String := Pir_Emit.Next_Reg (Ctx.E, "cs");
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, OutS & " = alloca [256 x i8], align 1");
               Pir_Emit.Emit_Inst (Ctx.E, "memset " & OutS & ", 0, 256, align 1");
               if AV.Kind = EK_Scalar then
                  -- To_Set (Singleton : Character)
                  declare
                     C64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), True);
                     EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cse");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & OutS & ", " & C64);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & EP & ", align 1");
                  end;
               elsif ATI.Kind = TK_Record then
                  -- To_Set (Span : Character_Range) -> { Low: i8 @0, High: i8 @1 }
                  declare
                     P1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csp1");
                     Lo8 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cslo");
                     Hi8 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cshi");
                     Lo6 : constant String := Emit_Widen_To_I64 (Ctx, Lo8, "i8", True);
                     Hi6 : constant String := Emit_Widen_To_I64 (Ctx, Hi8, "i8", True);
                     Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_lp");
                     Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_bd");
                     Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_dn");
                     I_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "csi");
                     Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "csc");
                     EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csep");
                     Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "csn");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Lo8 & " = load.i8 " & To_String (AV.Reg) & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, P1  & " = ptr_add.i64 " & To_String (AV.Reg) & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Hi8 & " = load.i8 " & P1 & ", align 1");
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Lo6 & ")");
                     Pir_Emit.Emit_Label (Ctx.E, Lp, I_R & ": i64");
                     Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_le_s.i64 " & I_R & ", " & Hi6);
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                     Pir_Emit.Emit_Label (Ctx.E, Bd);
                     Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & OutS & ", " & I_R);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & EP & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & I_R & ", 1");
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                     Pir_Emit.Emit_Label (Ctx.E, Dn);
                  end;
               else
                  declare
                     Comp_T  : constant Node_Id := Array_Component_Type (AV.Ada_Type);
                     Comp_TI : constant Type_Info := Get_Type_Info (Ctx, Comp_T);
                     SP, SL  : Unbounded_String;
                  begin
                     Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                     if Comp_TI.Kind = TK_Record then
                        -- To_Set (Ranges : Character_Ranges)
                        declare
                           OLp : constant String := Pir_Emit.Next_Label (Ctx.E, "csr_o");
                           OBd : constant String := Pir_Emit.Next_Label (Ctx.E, "csr_ob");
                           ILp : constant String := Pir_Emit.Next_Label (Ctx.E, "csr_i");
                           IBd : constant String := Pir_Emit.Next_Label (Ctx.E, "csr_ib");
                           ONx : constant String := Pir_Emit.Next_Label (Ctx.E, "csr_on");
                           Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "csr_dn");
                           OI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csri");
                           OC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrc");
                           Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "csro");
                           RP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrp");
                           RP1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrp1");
                           Lo8 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrlo");
                           Hi8 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrhi");
                           Lo6 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrl6");
                           Hi6 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrh6");
                           II  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrij");
                           IC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csric");
                           EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrep");
                           INx : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrin");
                           OIN : constant String := Pir_Emit.Next_Reg (Ctx.E, "csron");
                           ESz : constant Natural := Natural'Max (2, Elem_Storage_Size (Comp_TI));
                        begin
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & OLp & "(0)");
                           Pir_Emit.Emit_Label (Ctx.E, OLp, OI & ": i64");
                           Pir_Emit.Emit_Inst (Ctx.E, OC & " = cmp_lt_s.i64 " & OI & ", " & To_String (SL));
                           Pir_Emit.Emit_Term (Ctx.E, "br " & OC & ", " & OBd & ", " & Dn);
                           Pir_Emit.Emit_Label (Ctx.E, OBd);
                           Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & OI & ", " & Pir_Emit.Img (ESz));
                           Pir_Emit.Emit_Inst (Ctx.E, RP  & " = ptr_add.i64 " & To_String (SP) & ", " & Off);
                           Pir_Emit.Emit_Inst (Ctx.E, Lo8 & " = load.i8 " & RP & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, RP1 & " = ptr_add.i64 " & RP & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, Hi8 & " = load.i8 " & RP1 & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, Lo6 & " = zext.i64 " & Lo8);
                           Pir_Emit.Emit_Inst (Ctx.E, Hi6 & " = zext.i64 " & Hi8);
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & ILp & "(" & Lo6 & ")");
                           Pir_Emit.Emit_Label (Ctx.E, ILp, II & ": i64");
                           Pir_Emit.Emit_Inst (Ctx.E, IC & " = cmp_le_s.i64 " & II & ", " & Hi6);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & IC & ", " & IBd & ", " & ONx);
                           Pir_Emit.Emit_Label (Ctx.E, IBd);
                           Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & OutS & ", " & II);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & EP & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, INx & " = add.i64 " & II & ", 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & ILp & "(" & INx & ")");
                           Pir_Emit.Emit_Label (Ctx.E, ONx);
                           Pir_Emit.Emit_Inst (Ctx.E, OIN & " = add.i64 " & OI & ", 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & OLp & "(" & OIN & ")");
                           Pir_Emit.Emit_Label (Ctx.E, Dn);
                        end;
                     else
                        -- To_Set (Sequence : Character_Sequence)
                        declare
                           Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "css_lp");
                           Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "css_bd");
                           Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "css_dn");
                           Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "cssi");
                           Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "cssc");
                           CP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cssp");
                           Ch  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cssb");
                           C64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "css6");
                           EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csse");
                           Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "cssn");
                        begin
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                           Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                           Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                           Pir_Emit.Emit_Label (Ctx.E, Bd);
                           Pir_Emit.Emit_Inst (Ctx.E, CP  & " = ptr_add.i64 " & To_String (SP) & ", " & Idx);
                           Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load.i8 " & CP & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, C64 & " = zext.i64 " & Ch);
                           Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & OutS & ", " & C64);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & EP & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                           Pir_Emit.Emit_Label (Ctx.E, Dn);
                        end;
                     end if;
                  end;
               end if;
               Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 1;
               Res.Reg := To_Unbounded_String (OutS);
               return Res;
            end;
         elsif Subp_Low = "is_in" then
            Handled := True;
            declare
               EV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "element"));
               SV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
               C64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), True);
               EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mep");
               B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mb");
               R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mr");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & To_String (SV.Reg) & ", " & C64);
               Pir_Emit.Emit_Inst (Ctx.E, B  & " = load.i8 " & EP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, R  & " = cmp_ne.i8 " & B & ", 0");
               Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
               Res.Reg := To_Unbounded_String (R);
               return Res;
            end;
         elsif Subp_Low = "is_subset" or else Subp_Low = """<=""" or else Subp_Low = """=""" then
            Handled := True;
            declare
               LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               RV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
               Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_lp");
               Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_bd");
               Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_dn");
               Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "msi");
               Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "msc");
               P1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msp1");
               P2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msp2");
               B1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msb1");
               B2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msb2");
               Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mso");
               Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "msn");
               ResR : constant String := Pir_Emit.Next_Reg (Ctx.E, "msr");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", 256");
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(1)");
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & To_String (LV.Reg) & ", " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, P2 & " = ptr_add.i64 " & To_String (RV.Reg) & ", " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load.i8 " & P1 & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load.i8 " & P2 & ", align 1");
               if Subp_Low = """=""" then
                  Pir_Emit.Emit_Inst (Ctx.E, Ok & " = cmp_eq.i8 " & B1 & ", " & B2);
               else
                  declare
                     NL : constant String := Pir_Emit.Next_Reg (Ctx.E, "msnl");
                     HR : constant String := Pir_Emit.Next_Reg (Ctx.E, "mshr");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, NL & " = cmp_eq.i8 " & B1 & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, HR & " = cmp_ne.i8 " & B2 & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, Ok & " = or.i8 " & NL & ", " & HR);
                  end;
               end if;
               Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "br " & Ok & ", " & Lp & "(" & Nxt & "), " & Dn & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Dn, ResR & ": i8");
               Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
               Res.Reg := To_Unbounded_String (ResR);
               return Res;
            end;
         elsif Subp_Low = """not""" or else Subp_Low = """and""" or else Subp_Low = """or"""
           or else Subp_Low = """xor""" or else Subp_Low = """-"""
         then
            Handled := True;
            declare
               LV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               RV   : constant Expr_Val :=
                 (if Subp_Low = """not""" then LV else Emit_Expr (Ctx, Effective_Actual (Formals.Element (2))));
               OutS : constant String := Pir_Emit.Next_Reg (Ctx.E, "mso");
               Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "mb_lp");
               Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "mb_bd");
               Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "mb_dn");
               Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbi");
               Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbc");
               P1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbp1");
               P2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbp2");
               B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbb1");
               B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbb2");
               OutB : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbo");
               DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbd");
               Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbn");
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, OutS & " = alloca [256 x i8], align 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", 256");
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & To_String (LV.Reg) & ", " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load.i8 " & P1 & ", align 1");
               if Subp_Low = """not""" then
                  Pir_Emit.Emit_Inst (Ctx.E, OutB & " = xor.i8 " & B1 & ", 1");
               else
                  Pir_Emit.Emit_Inst (Ctx.E, P2 & " = ptr_add.i64 " & To_String (RV.Reg) & ", " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load.i8 " & P2 & ", align 1");
                  if Subp_Low = """and""" then
                     Pir_Emit.Emit_Inst (Ctx.E, OutB & " = and.i8 " & B1 & ", " & B2);
                  elsif Subp_Low = """or""" then
                     Pir_Emit.Emit_Inst (Ctx.E, OutB & " = or.i8 " & B1 & ", " & B2);
                  elsif Subp_Low = """xor""" then
                     Pir_Emit.Emit_Inst (Ctx.E, OutB & " = xor.i8 " & B1 & ", " & B2);
                  else
                     declare
                        NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbnr");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, NR   & " = xor.i8 " & B2 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, OutB & " = and.i8 " & B1 & ", " & NR);
                     end;
                  end if;
               end if;
               Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & OutS & ", " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & OutB & ", " & DP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn);
               Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 1;
               Res.Reg := To_Unbounded_String (OutS);
               return Res;
            end;
         elsif Subp_Low = "to_mapping" then
            Handled := True;
            declare
               FV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "from"));
               TV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "to"));
               FP, FL, TP, TL : Unbounded_String;
               DiffL : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmd");
               OutM  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmo");
               Seen  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tms");
               ILp   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_il");
               IBd   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_ib");
               IDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_id");
               II    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmi");
               IC    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmc");
               IB    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmb");
               IP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmp");
               INx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmn");
               FLp   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_fl");
               FBd   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_fb");
               FDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_fd");
               FI    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfi");
               FCnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfc");
               FCP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfp");
               TCP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmtp");
               FCh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfb");
               TCh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmtb");
               F64   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmf6");
               SP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmsp");
               SV    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmsv");
               Dup   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmdu");
               MP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmmp");
               FNx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfn");
            begin
               Get_Str_Ptr_Len64 (Ctx, FV, FP, FL);
               Get_Str_Ptr_Len64 (Ctx, TV, TP, TL);
               Pir_Emit.Emit_Inst (Ctx.E, DiffL & " = cmp_ne.i64 " & To_String (FL) & ", " & To_String (TL));
               Emit_Check_Fail_If (Ctx, DiffL, "@__ada_exc_translation_error");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, OutM & " = alloca [256 x i8], align 1");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, Seen & " = alloca [256 x i8], align 1");
               Pir_Emit.Emit_Inst (Ctx.E, "memset " & Seen & ", 0, 256, align 1");
               -- Init OutM[i] := i
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & ILp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, ILp, II & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, IC & " = cmp_lt_s.i64 " & II & ", 256");
               Pir_Emit.Emit_Term (Ctx.E, "br " & IC & ", " & IBd & ", " & IDn);
               Pir_Emit.Emit_Label (Ctx.E, IBd);
               Pir_Emit.Emit_Inst (Ctx.E, IB  & " = trunc.i8 " & II);
               Pir_Emit.Emit_Inst (Ctx.E, IP  & " = ptr_add.i64 " & OutM & ", " & II);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & IB & ", " & IP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, INx & " = add.i64 " & II & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & ILp & "(" & INx & ")");
               Pir_Emit.Emit_Label (Ctx.E, IDn);
               -- Apply From -> To with duplicate check
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & FLp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, FLp, FI & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, FCnd & " = cmp_lt_s.i64 " & FI & ", " & To_String (FL));
               Pir_Emit.Emit_Term (Ctx.E, "br " & FCnd & ", " & FBd & ", " & FDn);
               Pir_Emit.Emit_Label (Ctx.E, FBd);
               Pir_Emit.Emit_Inst (Ctx.E, FCP & " = ptr_add.i64 " & To_String (FP) & ", " & FI);
               Pir_Emit.Emit_Inst (Ctx.E, TCP & " = ptr_add.i64 " & To_String (TP) & ", " & FI);
               Pir_Emit.Emit_Inst (Ctx.E, FCh & " = load.i8 " & FCP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, TCh & " = load.i8 " & TCP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, F64 & " = zext.i64 " & FCh);
               Pir_Emit.Emit_Inst (Ctx.E, SP  & " = ptr_add.i64 " & Seen & ", " & F64);
               Pir_Emit.Emit_Inst (Ctx.E, SV  & " = load.i8 " & SP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, Dup & " = cmp_ne.i8 " & SV & ", 0");
               Emit_Check_Fail_If (Ctx, Dup, "@__ada_exc_translation_error");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & SP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, MP  & " = ptr_add.i64 " & OutM & ", " & F64);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & TCh & ", " & MP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, FNx & " = add.i64 " & FI & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & FLp & "(" & FNx & ")");
               Pir_Emit.Emit_Label (Ctx.E, FDn);
               Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 1;
               Res.Reg := To_Unbounded_String (OutM);
               return Res;
            end;
         elsif Subp_Low = "value" then
            Handled := True;
            declare
               MV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "map"));
               EV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "element"));
               -- Handle all-zero Identity constant cleanly!
               Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_lp");
               Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_bd");
               Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_dn");
               Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvi");
               Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvc");
               MP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvp");
               MB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvb");
               NZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvnz");
               Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvn");
               IsId : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvid");
               C64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), True);
               EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvep");
               Val : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvv");
               Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvs");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", 256");
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(1)");
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               Pir_Emit.Emit_Inst (Ctx.E, MP  & " = ptr_add.i64 " & To_String (MV.Reg) & ", " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, MB  & " = load.i8 " & MP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, NZ  & " = cmp_ne.i8 " & MB & ", 0");
               Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Dn & "(0), " & Lp & "(" & Nxt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn, IsId & ": i8");
               Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & To_String (MV.Reg) & ", " & C64);
               Pir_Emit.Emit_Inst (Ctx.E, Val & " = load.i8 " & EP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & IsId & ", " & To_String (EV.Reg) & ", " & Val);
               Res.Kind := EK_Scalar; Res.Ada_Type := Char_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
               Res.Reg := To_Unbounded_String (Sel);
               return Res;
            end;
         end if;
      end if;

      -- =====================================================================
      -- 16. Ada.Task_Identification
      -- =====================================================================
      if Pkg_Path = "ada.task_identification" then
         declare
            Dummy : Unbounded_String;
         begin
            if Subp_Low = "current_task" then
               Handled := True;
               declare
                  TP  : Unbounded_String;
                  RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_self", "", "ptr", TP, Nounwind => True);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := RTI.Pir_Type; Res.Align := 8;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (TP), "ptr", To_String (RTI.Pir_Type), True));
                  return Res;
               end;
            elsif Subp_Low = "abort_task" then
               Handled := True;
               declare
                  TV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  TP : constant String := Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "ptr", True);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_abort", TP, "void", Dummy, Nounwind => True);
                  return Res;
               end;
            elsif Subp_Low = "is_terminated" or else Subp_Low = "is_callable" then
               Handled := True;
               declare
                  TV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  TP  : constant String := Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "ptr", True);
                  Fn  : constant String := (if Subp_Low = "is_terminated" then "@__ada_task_terminated" else "@__ada_task_callable");
                  R32 : Unbounded_String;
                  B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tb");
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, TP, "i32", R32, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, B & " = cmp_ne.i32 " & To_String (R32) & ", 0");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (B);
                  return Res;
               end;
            elsif Subp_Low = """=""" then
               Handled := True;
               declare
                  LV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  Eq : constant String := Pir_Emit.Next_Reg (Ctx.E, "te");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq." & To_String (LV.Pir_Type) & " " & To_String (LV.Reg) & ", " & To_String (RV.Reg));
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (Eq);
                  return Res;
               end;
            end if;
         end;
      end if;

      return Res;
   end Try_Emit_Predefined_RTL_Call;

   -- =========================================================================
   -- Uniform Argument Marshaling & Copy-Out
   -- =========================================================================

   procedure Marshal_Arguments
     (Ctx       : in out Context;
      Formals   : Formal_Vecs.Vector;
      Is_C_ABI  : Boolean;
      Args_Buf  : in out Unbounded_String;
      Has_Args  : in out Boolean;
      Copy_Outs : out Call_CopyOut_Vecs.Vector;
      Ctrl_Ptrs : out Str_Vecs.Vector)
   is
      procedure Append_Arg (S : String) is
      begin
         if Has_Args then
            Append (Args_Buf, ", ");
         end if;
         Has_Args := True;
         Append (Args_Buf, S);
      end Append_Arg;

      function Unwrap_Parens (N : Node_Id) return Node_Id is
         Cur : Node_Id := N;
      begin
         while Node_Valid (Cur)
           and then Get_Node (Cur).Elem_Kind = An_Expression
           and then Get_Node (Cur).Expr_Kind = A_Parenthesized_Expression
         loop
            Cur := Get_Node (Cur).C1;
         end loop;
         return Cur;
      end Unwrap_Parens;

      function Expr_Def_Node (N : Node_Id) return Node_Id is
         Cur : constant Node_Id := Unwrap_Parens (N);
      begin
         if not Node_Valid (Cur) then
            return Nil_Node_Id;
         end if;
         if Node_Valid (Get_Node (Cur).Sem_Def) then
            return Get_Node (Cur).Sem_Def;
         end if;
         if Get_Node (Cur).Elem_Kind = An_Expression
           and then Get_Node (Cur).Expr_Kind = A_Selected_Component
           and then Node_Valid (Get_Node (Cur).C2)
         then
            return Get_Node (Get_Node (Cur).C2).Sem_Def;
         end if;
         return Nil_Node_Id;
      end Expr_Def_Node;

      function Eval_Access_Level_I32 (Act_E : Node_Id; AV : Expr_Val) return String is
         E : constant Node_Id := Unwrap_Parens (Act_E);
      begin
         if not Node_Valid (E) then
            return "0";
         end if;
         declare
            ER : constant Node_Rec := Get_Node (E);
         begin
            if ER.Elem_Kind = An_Expression then
               if ER.Expr_Kind in A_Null_Literal
                                | An_Allocation_From_Subtype
                                | An_Allocation_From_Qualified_Expression
               then
                  return "0";
               elsif ER.Expr_Kind = An_Attribute_Reference then
                  declare
                     Pfx : Node_Id := Unwrap_Parens (ER.C1);
                  begin
                     while Node_Valid (Pfx)
                       and then Get_Node (Pfx).Elem_Kind = An_Expression
                       and then Get_Node (Pfx).Expr_Kind in An_Indexed_Component | A_Slice
                     loop
                        Pfx := Unwrap_Parens (Get_Node (Pfx).C1);
                     end loop;
                     declare
                        Def : constant Node_Id := Expr_Def_Node (Pfx);
                     begin
                        if Node_Valid (Def) then
                           return Pir_Emit.Img (Accessibility_Level (Decl_Of_Def_Name (Def)));
                        end if;
                     end;
                  end;
                  return "0";
               end if;
            end if;
         end;
         declare
            Def : constant Node_Id := Expr_Def_Node (E);
         begin
            if Node_Valid (Def) and then Ctx.Vars.Contains (Def) then
               declare
                  VI : constant Var_Info := Ctx.Vars.Element (Def);
               begin
                  if Length (VI.Acc_Level_Reg) > 0 then
                     return To_String (VI.Acc_Level_Reg);
                  end if;
               end;
            end if;
         end;
         if Node_Valid (AV.Ada_Type) and then Is_Access (AV.Ada_Type) then
            return Pir_Emit.Img (Accessibility_Level (AV.Ada_Type));
         end if;
         return "0";
      end Eval_Access_Level_I32;

      function Eval_Constrained_I8 (Act_E : Node_Id) return String is
         E : constant Node_Id := Unwrap_Parens (Act_E);
      begin
         if not Node_Valid (E) then
            return "1";
         end if;
         declare
            ER : constant Node_Rec := Get_Node (E);
         begin
            if ER.Elem_Kind = An_Expression and then ER.Expr_Kind = An_Explicit_Dereference then
               -- RM 3.7.2(4): Heap-allocated objects are always constrained
               return "1";
            end if;
            if ER.Elem_Kind = An_Expression
              and then ER.Expr_Kind in An_Identifier | A_Selected_Component
            then
               declare
                  Def : constant Node_Id := Expr_Def_Node (E);
               begin
                  if Node_Valid (Def) and then Ctx.Vars.Contains (Def) then
                     declare
                        VI : constant Var_Info := Ctx.Vars.Element (Def);
                     begin
                        if Length (VI.Constrained_Reg) > 0 then
                           return To_String (VI.Constrained_Reg);
                        end if;
                        if VI.Is_Constrained then
                           return "1";
                        end if;
                        declare
                           Decl_N : constant Node_Id := Decl_Of_Def_Name (Def);
                        begin
                           if Node_Valid (Decl_N) then
                              declare
                                 DR : constant Node_Rec := Get_Node (Decl_N);
                              begin
                                 if DR.Decl_Kind in A_Constant_Declaration | A_Component_Declaration then
                                    return "1";
                                 elsif DR.Decl_Kind = A_Variable_Declaration
                                   and then Node_Valid (DR.C1)
                                   and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (Get_Node (DR.C1).C2)
                                 then
                                    return "1";
                                 end if;
                              end;
                           end if;
                        end;
                        if Node_Valid (VI.Ada_Type) and then not Is_Unconstrained (VI.Ada_Type) then
                           return "1";
                        end if;
                        return "0";
                     end;
                  end if;
               end;
            end if;
            if Node_Valid (ER.Sem_Type) and then not Is_Unconstrained (ER.Sem_Type) then
               return "1";
            end if;
         end;
         return "0";
      end Eval_Constrained_I8;
   begin
      Copy_Outs.Clear;
      Ctrl_Ptrs.Clear;

      for K in 1 .. Natural (Formals.Length) loop
         declare
            FP          : constant Formal_Param := Formals.Element (K);
            Act_E       : constant Node_Id := Effective_Actual (FP);
            FTI         : constant Type_Info := Get_Type_Info (Ctx, FP.Param_Type);
            Is_O        : constant Boolean := FP.Mode in An_Out_Mode | An_In_Out_Mode;
            Is_Mut_Disc : constant Boolean :=
              not Is_C_ABI
              and then not FP.Is_Access
              and then Is_O
              and then FTI.Kind = TK_Record
              and then Has_Defaulted_Discriminants (FP.Param_Type);
         begin
            if FP.Is_Access then
               -- Anonymous access parameter: pass pointer + hidden i32 accessibility level
               declare
                  AV : constant Expr_Val := Emit_Expr (Ctx, Act_E, FP.Param_Type);
               begin
                  Append_Arg (To_String (AV.Reg));
                  if not Is_C_ABI then
                     Append_Arg (Eval_Access_Level_I32 (Act_E, AV));
                  end if;
                  if Node_Valid (FP.Param_Type) and then Is_Tagged (FP.Param_Type) then
                     Ctrl_Ptrs.Append (AV.Reg);
                  end if;
               end;
            elsif FTI.Kind = TK_Scalar then
               if Is_O then
                  -- Scalar out / in out: copy-in/copy-out via stack temp
                  -- Handles bitfields, bit-packed array elements, and nested view conversions (RM 4.6(51), 6.4.1(17))
                  declare
                     Inner_Act  : Node_Id;
                     Conv_Chain : Node_Vecs.Vector;
                  begin
                     Peel_View_Conversions (Act_E, Inner_Act, Conv_Chain);
                     declare
                        LV   : constant Expr_Val  := Emit_LValue (Ctx, Inner_Act);
                        LTI  : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                        Tmp  : constant String    := Pir_Emit.Next_Reg (Ctx.E, "argt");
                        FPir : constant String    := To_String (FTI.Pir_Type);
                        FAln : constant Natural   := Natural'Max (1, FTI.Align);
                        CO   : Copy_Out_Item;
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & FPir & ", align " & Pir_Emit.Img (FAln));
                        if FP.Mode = An_In_Out_Mode then
                           declare
                              Cur_V    : Unbounded_String :=
                                To_Unbounded_String (Emit_Load_Scalar_From_LValue (Ctx, LV, LTI));
                              Cur_T    : Node_Id          := LV.Ada_Type;
                              Cur_Pir  : Unbounded_String := LTI.Pir_Type;
                           begin
                              -- Walk view conversions from innermost to outermost on copy-in
                              for CI in reverse 1 .. Natural (Conv_Chain.Length) loop
                                 declare
                                    Mid_T  : constant Node_Id   := Conv_Chain.Element (CI);
                                    Mid_TI : constant Type_Info := Get_Type_Info (Ctx, Mid_T);
                                    Mid_V  : constant String    := Emit_Typed_Scalar_Convert
                                      (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir),
                                       Mid_T, To_String (Mid_TI.Pir_Type), Check_Range => True);
                                 begin
                                    Cur_V   := To_Unbounded_String (Mid_V);
                                    Cur_T   := Mid_T;
                                    Cur_Pir := Mid_TI.Pir_Type;
                                 end;
                              end loop;
                              declare
                                 In_V : constant String := Emit_Typed_Scalar_Convert
                                   (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir), FP.Param_Type, FPir, True);
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, "store." & FPir & " " & In_V & ", " & Tmp & ", align " & Pir_Emit.Img (FAln));
                              end;
                           end;
                        else
                           Pir_Emit.Emit_Inst (Ctx.E, "memset " & Tmp & ", 0, " & Pir_Emit.Img (Natural'Max (1, FTI.Byte_Size)) & ", align " & Pir_Emit.Img (FAln));
                        end if;
                        Append_Arg (Tmp);
                        CO.Dst_Addr         := LV.Reg;
                        CO.Tmp_Addr         := To_Unbounded_String (Tmp);
                        CO.Dst_Type         := LV.Ada_Type;
                        CO.Src_Type         := FP.Param_Type;
                        CO.Dst_Pir          := LTI.Pir_Type;
                        CO.Src_Pir          := FTI.Pir_Type;
                        CO.Dst_Aln          := Natural'Max (1, Natural'Min (Natural'Max (1, LV.Align), Natural'Max (1, LTI.Align)));
                        CO.Src_Aln          := FAln;
                        CO.Is_Bitfield      := LV.Is_Bitfield;
                        CO.Bit_Off          := LV.Bit_Off;
                        CO.Bit_Size         := LV.Bit_Size;
                        CO.Field_Span_Bytes := LV.Field_Span_Bytes;
                        CO.Is_Bit_Packed    := LV.Is_Bit_Packed;
                        CO.Bit_Idx_Reg      := LV.Bit_Idx_Reg;
                        if To_String (LTI.Pir_Type) = "ptr" and then LV.NDims > 0 then
                           CO.Has_Acc_Constr := True;
                           CO.Acc_NDims      := LV.NDims;
                           CO.Acc_Lo_Regs    := LV.First_Regs;
                           CO.Acc_Hi_Regs    := LV.Last_Regs;
                        end if;
                        CO.Conv_Chain       := Conv_Chain;
                        Copy_Outs.Append (CO);
                     end;
                  end;
               else
                  -- Scalar in: evaluate & convert to formal PIR type
                  declare
                     AV   : constant Expr_Val := Emit_Expr (Ctx, Act_E, FP.Param_Type);
                     FPir : constant String := To_String (FTI.Pir_Type);
                     Conv : constant String := Emit_Typed_Scalar_Convert
                       (Ctx, To_String (AV.Reg), AV.Ada_Type, To_String (AV.Pir_Type),
                        FP.Param_Type, FPir, Check_Range => not Is_C_ABI);
                  begin
                     Append_Arg (Conv);
                  end;
               end if;

            elsif FTI.Kind = TK_Unconstrained_Array
              or else (FTI.Kind = TK_Constrained_Array and then FTI.Is_Dynamic)
            then
               -- Pass pointer to @AdaArrDesc<ND>, or raw element pointer for C ABI (RM B.3(69))
               declare
                  AV : constant Expr_Val :=
                    (if Is_O then Emit_LValue (Ctx, Act_E) else Emit_Expr (Ctx, Act_E, FP.Param_Type));
               begin
                  if Is_C_ABI then
                     Append_Arg (To_String (AV.Reg));
                  else
                     declare
                        ND       : constant Natural := Positive'Max (1, FTI.NDims);
                        DTy      : constant String  := Get_Arr_Desc_Type (Ctx, ND);
                        Desc     : constant String  := Pir_Emit.Next_Reg (Ctx.E, "ad");
                        F_Arr    : Str_Array;
                        L_Arr    : Str_Array;
                        Data_Ptr : Unbounded_String := AV.Reg;
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, Desc & " = alloca " & DTy & ", align 8");
                        for D in 1 .. ND loop
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, AV, D, F_Arr (D), L_Arr (D));
                        end loop;
                        -- Non-byte-aligned bit-packed Boolean slice: copy into 0-based packed temp buffer
                        -- (and copy back on out / in out!) so callee sees bit 0 at index 'First!
                        if ND = 1 and then AV.Is_Bit_Packed and then Length (AV.Bit_Idx_Reg) > 0 then
                           declare
                              Len_R    : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F_Arr (1)), To_String (L_Arr (1)));
                              P7       : constant String := Pir_Emit.Next_Reg (Ctx.E, "psp7");
                              Bytes_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "psby");
                              Alloc_Sz : constant String := Pir_Emit.Next_Reg (Ctx.E, "pssz");
                              Tmp_Ptr  : Unbounded_String;
                              Has_B    : constant String := Pir_Emit.Next_Reg (Ctx.E, "pshb");
                              Z_Do     : constant String := Pir_Emit.Next_Label (Ctx.E, "psz_d");
                              Z_Dn     : constant String := Pir_Emit.Next_Label (Ctx.E, "psz_e");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, P7 & " = add.i64 " & Len_R & ", 7");
                              Pir_Emit.Emit_Inst (Ctx.E, Bytes_R & " = shr.i64 " & P7 & ", 3");
                              Pir_Emit.Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & Bytes_R & ", 1");
                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_Sz & ", 1", "ptr", Tmp_Ptr);
                              Pir_Emit.Emit_Inst (Ctx.E, Has_B & " = cmp_gt_s.i64 " & Bytes_R & ", 0");
                              Pir_Emit.Emit_Term (Ctx.E, "br " & Has_B & ", " & Z_Do & ", " & Z_Dn);
                              Pir_Emit.Emit_Label (Ctx.E, Z_Do);
                              Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Tmp_Ptr) & ", 0, " & Bytes_R & ", align 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Z_Dn);
                              Pir_Emit.Emit_Label (Ctx.E, Z_Dn);
                              if FP.Mode /= An_Out_Mode then
                                 declare
                                    IV_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "psi_iv");
                                    Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "psi_h");
                                    Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "psi_b");
                                    End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "psi_e");
                                    Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psii");
                                    Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psic");
                                    S_Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psis");
                                    S_Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psib");
                                    S_Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psio");
                                    S_B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psi8");
                                    S_Ptr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psip");
                                    S_Val   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psiv");
                                    S_Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psih");
                                    Bit     : constant String := Pir_Emit.Next_Reg (Ctx.E, "psit");
                                    D_Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdb");
                                    D_Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdo");
                                    D_B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psd8");
                                    D_Ptr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdp");
                                    D_Old   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdv");
                                    D_Msk   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdm");
                                    D_Inv   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdi");
                                    D_Clr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdc");
                                    D_Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psds");
                                    D_New   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psdn");
                                    Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psin");
                                 begin
                                    Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                                    Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                                    Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                                    Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & Len_R);
                                    Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                                    Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                                    Pir_Emit.Emit_Inst (Ctx.E, S_Idx & " = add.i64 " & To_String (AV.Bit_Idx_Reg) & ", " & Cur_I);
                                    Pir_Emit.Emit_Inst (Ctx.E, S_Byt & " = shr.i64 " & S_Idx & ", 3");
                                    Pir_Emit.Emit_Inst (Ctx.E, S_Bit & " = and.i64 " & S_Idx & ", 7");
                                    Pir_Emit.Emit_Inst (Ctx.E, S_B8 & " = trunc.i8 " & S_Bit);
                                    Pir_Emit.Emit_Inst (Ctx.E, S_Ptr & " = ptr_add.i64 " & To_String (AV.Reg) & ", " & S_Byt);
                                    Pir_Emit.Emit_Inst (Ctx.E, S_Val & " = load.i8 " & S_Ptr & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, S_Sh & " = shr.i8 " & S_Val & ", " & S_B8);
                                    Pir_Emit.Emit_Inst (Ctx.E, Bit & " = and.i8 " & S_Sh & ", 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Byt & " = shr.i64 " & Cur_I & ", 3");
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Bit & " = and.i64 " & Cur_I & ", 7");
                                    Pir_Emit.Emit_Inst (Ctx.E, D_B8 & " = trunc.i8 " & D_Bit);
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Ptr & " = ptr_add.i64 " & To_String (Tmp_Ptr) & ", " & D_Byt);
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Old & " = load.i8 " & D_Ptr & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Msk & " = shl.i8 1, " & D_B8);
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Inv & " = xor.i8 " & D_Msk & ", -1");
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Clr & " = and.i8 " & D_Old & ", " & D_Inv);
                                    Pir_Emit.Emit_Inst (Ctx.E, D_Sh & " = shl.i8 " & Bit & ", " & D_B8);
                                    Pir_Emit.Emit_Inst (Ctx.E, D_New & " = or.i8 " & D_Clr & ", " & D_Sh);
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & D_New & ", " & D_Ptr & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                                    Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                                    Pir_Emit.Emit_Label (Ctx.E, End_L);
                                 end;
                              end if;
                              Data_Ptr := Tmp_Ptr;
                              if Is_O then
                                 declare
                                    CO : Copy_Out_Item;
                                 begin
                                    CO.Is_Packed_Slice := True;
                                    CO.Dst_Addr        := AV.Reg;
                                    CO.Tmp_Addr        := Tmp_Ptr;
                                    CO.Bit_Idx_Reg     := AV.Bit_Idx_Reg;
                                    CO.Slice_Len_Reg   := To_Unbounded_String (Len_R);
                                    Copy_Outs.Append (CO);
                                 end;
                              end if;
                           end;
                        end if;
                        A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, Desc, To_String (Data_Ptr), F_Arr, L_Arr, ND);
                        Append_Arg (Desc);
                     end;
                  end if;
               end;

            elsif FTI.Kind = TK_Task then
               if Is_O then
                  declare
                     LV : constant Expr_Val := Emit_LValue (Ctx, Act_E);
                  begin
                     Append_Arg (To_String (LV.Reg));
                  end;
               else
                  declare
                     AV : constant Expr_Val := Emit_Expr (Ctx, Act_E, FP.Param_Type);
                  begin
                     Append_Arg (To_String (AV.Reg));
                  end;
               end if;

            else
               -- Record / Tagged / Class-Wide / Constrained Static Array / Fat Subp / Protected: pass ptr
               -- Special case: RM 13.6 untagged record view conversion (change of representation) on out / in out!
               declare
                  Inner_Act  : Node_Id := Act_E;
                  Conv_Chain : Node_Vecs.Vector;
                  Handled_RC : Boolean := False;
               begin
                  if Is_O and then FTI.Kind = TK_Record and then not FTI.Is_Tagged then
                     Peel_View_Conversions (Act_E, Inner_Act, Conv_Chain);
                     if not Conv_Chain.Is_Empty then
                        declare
                           LV : constant Expr_Val := Emit_LValue (Ctx, Inner_Act);
                        begin
                           if Node_Valid (LV.Ada_Type)
                             and then Base_Type_Decl (FP.Param_Type) /= Base_Type_Decl (LV.Ada_Type)
                           then
                              declare
                                 Sz  : constant Natural := Natural'Max (1, FTI.Byte_Size);
                                 Aln : constant Natural := Natural'Max (1, FTI.Align);
                                 Tmp : constant String  := Pir_Emit.Next_Reg (Ctx.E, "rarg");
                                 CO  : Copy_Out_Item;
                              begin
                                 Pir_Emit.Emit_Entry_Alloca
                                   (Ctx.E, Tmp & " = alloca.ptr " & Pir_Emit.Img (Sz) & ", align " & Pir_Emit.Img (Aln));
                                 Pir_Emit.Emit_Inst
                                   (Ctx.E, "memset " & Tmp & ", 0, " & Pir_Emit.Img (Sz) & ", align " & Pir_Emit.Img (Aln));
                                 -- Copy in even for 'out' so discriminants are readable on entry (RM 6.4.1(12))!
                                 A95_CG_Expr.Composite.Emit_Copy_Composite
                                   (Ctx, Tmp, LV, FP.Param_Type, Is_Assign => False, Register_Fin => False);
                                 Append_Arg (Tmp);
                                 if Is_Mut_Disc then
                                    declare
                                       Has_Con_Conv : Boolean := False;
                                    begin
                                       for CI in 1 .. Natural (Conv_Chain.Length) loop
                                          if Node_Valid (Conv_Chain.Element (CI))
                                            and then not Is_Unconstrained (Conv_Chain.Element (CI))
                                          then
                                             Has_Con_Conv := True;
                                             exit;
                                          end if;
                                       end loop;
                                       if Has_Con_Conv then
                                          Append_Arg (Emit_Int_Const (Ctx, 1, "i8", "cn"));
                                       else
                                          Append_Arg (Eval_Constrained_I8 (Inner_Act));
                                       end if;
                                    end;
                                 end if;
                                 CO.Dst_Addr         := LV.Reg;
                                 CO.Tmp_Addr         := To_Unbounded_String (Tmp);
                                 CO.Dst_Type         := LV.Ada_Type;
                                 CO.Src_Type         := FP.Param_Type;
                                 CO.Dst_Pir          := LV.Pir_Type;
                                 CO.Src_Pir          := FTI.Pir_Type;
                                 CO.Dst_Aln          := Natural'Max (1, LV.Align);
                                 CO.Src_Aln          := Aln;
                                 CO.Is_Composite_Rep := True;
                                 CO.Conv_Chain       := Conv_Chain;
                                 Copy_Outs.Append (CO);
                                 Handled_RC := True;
                              end;
                           end if;
                        end;
                     end if;
                  end if;

                  if not Handled_RC then
                     declare
                        AV : constant Expr_Val :=
                          (if Is_O then Emit_LValue (Ctx, Act_E) else Emit_Expr (Ctx, Act_E, FP.Param_Type));
                     begin
                        Append_Arg (To_String (AV.Reg));
                        if Is_Mut_Disc then
                           Append_Arg (Eval_Constrained_I8 (Act_E));
                        end if;
                        if FTI.Is_Tagged or else FTI.Kind = TK_Class_Wide then
                           Ctrl_Ptrs.Append (AV.Reg);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
   end Marshal_Arguments;

   procedure Emit_Call_Copy_Outs (Ctx : in out Context; Copy_Outs : Call_CopyOut_Vecs.Vector) is
   begin
      if Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      for I in 1 .. Natural (Copy_Outs.Length) loop
         declare
            CO : constant Copy_Out_Item := Copy_Outs.Element (I);
         begin
            if CO.Is_Packed_Slice then
               -- Copy modified bits back from 0-based temp packed buffer into non-byte-aligned slice!
               declare
                  IV_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "pso_iv");
                  Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "pso_h");
                  Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "pso_b");
                  End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "pso_e");
                  Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psoi");
                  Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psoc");
                  S_Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psob");
                  S_Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psoo");
                  S_B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "pso8");
                  S_Ptr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psop");
                  S_Val   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psov");
                  S_Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psoh");
                  Bit     : constant String := Pir_Emit.Next_Reg (Ctx.E, "psot");
                  D_Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psox");
                  D_Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqb");
                  D_Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqo");
                  D_B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psq8");
                  D_Ptr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqp");
                  D_Old   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqv");
                  D_Msk   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqm");
                  D_Inv   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqi");
                  D_Clr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqc");
                  D_Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqs");
                  D_New   : constant String := Pir_Emit.Next_Reg (Ctx.E, "psqn");
                  Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "pson");
               begin
                  Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                  Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (CO.Slice_Len_Reg));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                  Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                  Pir_Emit.Emit_Inst (Ctx.E, S_Byt & " = shr.i64 " & Cur_I & ", 3");
                  Pir_Emit.Emit_Inst (Ctx.E, S_Bit & " = and.i64 " & Cur_I & ", 7");
                  Pir_Emit.Emit_Inst (Ctx.E, S_B8 & " = trunc.i8 " & S_Bit);
                  Pir_Emit.Emit_Inst (Ctx.E, S_Ptr & " = ptr_add.i64 " & To_String (CO.Tmp_Addr) & ", " & S_Byt);
                  Pir_Emit.Emit_Inst (Ctx.E, S_Val & " = load.i8 " & S_Ptr & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, S_Sh & " = shr.i8 " & S_Val & ", " & S_B8);
                  Pir_Emit.Emit_Inst (Ctx.E, Bit & " = and.i8 " & S_Sh & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, D_Idx & " = add.i64 " & To_String (CO.Bit_Idx_Reg) & ", " & Cur_I);
                  Pir_Emit.Emit_Inst (Ctx.E, D_Byt & " = shr.i64 " & D_Idx & ", 3");
                  Pir_Emit.Emit_Inst (Ctx.E, D_Bit & " = and.i64 " & D_Idx & ", 7");
                  Pir_Emit.Emit_Inst (Ctx.E, D_B8 & " = trunc.i8 " & D_Bit);
                  Pir_Emit.Emit_Inst (Ctx.E, D_Ptr & " = ptr_add.i64 " & To_String (CO.Dst_Addr) & ", " & D_Byt);
                  Pir_Emit.Emit_Inst (Ctx.E, D_Old & " = load.i8 " & D_Ptr & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, D_Msk & " = shl.i8 1, " & D_B8);
                  Pir_Emit.Emit_Inst (Ctx.E, D_Inv & " = xor.i8 " & D_Msk & ", -1");
                  Pir_Emit.Emit_Inst (Ctx.E, D_Clr & " = and.i8 " & D_Old & ", " & D_Inv);
                  Pir_Emit.Emit_Inst (Ctx.E, D_Sh & " = shl.i8 " & Bit & ", " & D_B8);
                  Pir_Emit.Emit_Inst (Ctx.E, D_New & " = or.i8 " & D_Clr & ", " & D_Sh);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & D_New & ", " & D_Ptr & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Pir_Emit.Emit_Label (Ctx.E, End_L);
               end;
            elsif CO.Is_Composite_Rep then
               declare
                  Src_EV       : Expr_Val;
                  Has_Con_Conv : Boolean := False;
               begin
                  for CI in 1 .. Natural (CO.Conv_Chain.Length) loop
                     if Node_Valid (CO.Conv_Chain.Element (CI))
                       and then not Is_Unconstrained (CO.Conv_Chain.Element (CI))
                     then
                        Has_Con_Conv := True;
                        exit;
                     end if;
                  end loop;
                  Src_EV.Kind     := EK_Addr;
                  Src_EV.Reg      := CO.Tmp_Addr;
                  Src_EV.Ada_Type := CO.Src_Type;
                  Src_EV.Pir_Type := CO.Src_Pir;
                  Src_EV.Align    := CO.Src_Aln;
                  A95_CG_Expr.Composite.Emit_Copy_Composite
                    (Ctx, To_String (CO.Dst_Addr), Src_EV, CO.Dst_Type,
                     Is_Assign => True, Register_Fin => False,
                     Dst_Constrained => Has_Con_Conv);
               end;
            else
               declare
                  Raw     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cout");
                  Cur_V   : Unbounded_String;
                  Cur_T   : Node_Id          := CO.Src_Type;
                  Cur_Pir : Unbounded_String := CO.Src_Pir;
               begin
                  Pir_Emit.Emit_Inst
                    (Ctx.E, Raw & " = load." & To_String (CO.Src_Pir) & " "
                     & To_String (CO.Tmp_Addr) & ", align " & Pir_Emit.Img (CO.Src_Aln));
                  Cur_V := To_Unbounded_String (Raw);
                  -- RM 4.6(51), 6.4.1(17): Check every intermediate view conversion layer on copy-out!
                  for CI in 1 .. Natural (CO.Conv_Chain.Length) loop
                     declare
                        Mid_T  : constant Node_Id   := CO.Conv_Chain.Element (CI);
                        Mid_TI : constant Type_Info := Get_Type_Info (Ctx, Mid_T);
                        Mid_V  : constant String    := Emit_Typed_Scalar_Convert
                          (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir),
                           Mid_T, To_String (Mid_TI.Pir_Type), Check_Range => True);
                     begin
                        Cur_V   := To_Unbounded_String (Mid_V);
                        Cur_T   := Mid_T;
                        Cur_Pir := Mid_TI.Pir_Type;
                     end;
                  end loop;
                  if CO.Has_Acc_Constr and then Node_Valid (CO.Dst_Type)
                    and then Get_Node (CO.Dst_Type).Elem_Kind = A_Definition
                    and then Get_Node (CO.Dst_Type).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (CO.Dst_Type).C2)
                  then
                     declare
                        CR : constant Node_Rec := Get_Node (Get_Node (CO.Dst_Type).C2);
                        ND : constant Natural  := Natural'Min (CO.Acc_NDims, List_Length (CR.L1));
                     begin
                        for D in 1 .. ND loop
                           declare
                              Item_N : constant Node_Id := List_Item (CR.L1, D);
                           begin
                              if Length (CO.Acc_Lo_Regs (D)) > 0 then
                                 Ctx.Dyn_Sub_Lo.Include (Item_N, CO.Acc_Lo_Regs (D));
                              end if;
                              if Length (CO.Acc_Hi_Regs (D)) > 0 then
                                 Ctx.Dyn_Sub_Hi.Include (Item_N, CO.Acc_Hi_Regs (D));
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
                  declare
                     Val : constant String := Emit_Typed_Scalar_Convert
                       (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir),
                        CO.Dst_Type, To_String (CO.Dst_Pir), Check_Range => True);
                  begin
                     Emit_Store_Scalar_To_LValue
                       (Ctx           => Ctx,
                        Dst_Addr      => To_String (CO.Dst_Addr),
                        Dst_Pir       => To_String (CO.Dst_Pir),
                        Dst_Aln       => CO.Dst_Aln,
                        Val_Reg       => Val,
                        Is_Bitfield   => CO.Is_Bitfield,
                        Bit_Off       => CO.Bit_Off,
                        Bit_Size      => CO.Bit_Size,
                        Span_Bytes    => CO.Field_Span_Bytes,
                        Is_Bit_Packed => CO.Is_Bit_Packed,
                        Bit_Idx_Reg   => To_String (CO.Bit_Idx_Reg));
                  end;
               end;
            end if;
         end;
      end loop;
   end Emit_Call_Copy_Outs;

   function Make_Call_Result
     (Ctx        : in out Context;
      Is_Func    : Boolean;
      Ret_Type   : Node_Id;
      Ret_Comp   : Boolean;
      Ret_Uncon  : Boolean;
      Ret_CW     : Boolean;
      Ret_Buf    : String;
      Ret_Scalar : String) return Expr_Val
   is
      Res : Expr_Val;
   begin
      if not Is_Func or else not Node_Valid (Ret_Type) then
         return Res;
      end if;

      declare
         RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_Type);
      begin
         if not Ret_Comp then
            Res.Kind     := EK_Scalar;
            Res.Reg      := To_Unbounded_String (Ret_Scalar);
            Res.Ada_Type := Ret_Type;
            Res.Pir_Type := (if RTI.Kind = TK_Task then To_Unbounded_String ("ptr") else RTI.Pir_Type);
            Res.Align    := Elem_Storage_Align (RTI);
            return Res;
         elsif Ret_Uncon then
            A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Ret_Buf, Ret_Type, Res);
            return Res;
         elsif Ret_CW then
            declare
               Obj_P : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwr");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Obj_P & " = load.ptr " & Ret_Buf & ", align 8");
               Res.Kind     := EK_Addr;
               Res.Reg      := To_Unbounded_String (Obj_P);
               Res.Ada_Type := Ret_Type;
               Res.Pir_Type := To_Unbounded_String ("ptr");
               Res.Align    := 8;
               return Res;
            end;
         elsif RTI.Kind = TK_Fat_Subp then
            Res.Kind     := EK_Fat_Subp;
            Res.Reg      := To_Unbounded_String (Ret_Buf);
            Res.Ada_Type := Ret_Type;
            Res.Pir_Type := To_Unbounded_String ("@AdaFatSubp");
            Res.Align    := 8;
            return Res;
         else
            Res.Kind     := EK_Addr;
            Res.Reg      := To_Unbounded_String (Ret_Buf);
            Res.Ada_Type := Ret_Type;
            Res.Pir_Type := RTI.Pir_Type;
            Res.Align    := Elem_Storage_Align (RTI);
            return Res;
         end if;
      end;
   end Make_Call_Result;

   function Alloc_Return_Buffer
     (Ctx       : in out Context;
      Ret_Type  : Node_Id;
      Ret_Uncon : Boolean;
      Ret_CW    : Boolean) return String
   is
      RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_Type);
      Buf : constant String := Pir_Emit.Next_Reg (Ctx.E, "retb");
   begin
      if Ret_Uncon then
         Pir_Emit.Emit_Entry_Alloca
           (Ctx.E, Buf & " = alloca " & Get_Arr_Desc_Type (Ctx, RTI.NDims) & ", align 8");
      elsif Ret_CW then
         Pir_Emit.Emit_Entry_Alloca (Ctx.E, Buf & " = alloca ptr, align 8");
      else
         Pir_Emit.Emit_Entry_Alloca
           (Ctx.E, Buf & " = alloca " & Elem_Storage_Pir_Type (Ctx, RTI)
            & ", align " & Pir_Emit.Img (Elem_Storage_Align (RTI)));
      end if;
      return Buf;
   end Alloc_Return_Buffer;

   -- =========================================================================
   -- Wrapper Thunk Generator for P'Access
   -- =========================================================================

   function Ensure_Subp_Thunk (Ctx : in out Context; Subp_Decl : Node_Id) return String is
      Info : Subp_Info := Resolve_Or_Register_Subp (Ctx, Subp_Decl);
   begin
      if Length (Info.Thunk_Sym) > 0 then
         return To_String (Info.Thunk_Sym);
      end if;

      -- If subprogram already accepts %__sl as parameter 0, no wrapper needed!
      if Info.Needs_SL then
         Ensure_Extern_Subp (Ctx, Info);
         Info.Thunk_Sym := Info.Pir_Name;
         Ctx.Subps.Include (Info.Decl_Node, Info);
         return To_String (Info.Pir_Name);
      end if;

      declare
         Thunk_Sym : constant String := "@__ada_thunk_" & Strip_At (To_String (Info.Pir_Name));
         Saved_E   : Pir_Emit.Func_Buffer;
         Snap      : Subp_State_Snapshot;
         Sig_With_SL : constant String := Build_Param_Sig
           (Ctx        => Ctx,
            Decl_Node  => Info.Decl_Node,
            Needs_SL   => True,
            Ret_Comp   => Info.Ret_Composite,
            Ret_Type   => Info.Ret_Type,
            With_Names => True,
            Is_C_ABI   => False);
         Formals   : Formal_Vecs.Vector;
         Fwd_Args  : Unbounded_String;
         First_A   : Boolean := True;
         Ret_Pir   : Unbounded_String := To_Unbounded_String ("void");
      begin
         Info.Thunk_Sym := To_Unbounded_String (Thunk_Sym);
         Ctx.Subps.Include (Info.Decl_Node, Info);
         Ensure_Extern_Subp (Ctx, Info);

         if Info.Is_Function and then not Info.Ret_Composite and then Node_Valid (Info.Ret_Type) then
            declare
               RTI : constant Type_Info := Get_Type_Info (Ctx, Info.Ret_Type);
            begin
               Ret_Pir := (if RTI.Kind = TK_Task then To_Unbounded_String ("ptr") else RTI.Pir_Type);
            end;
         end if;

         Collect_Formals (Get_Node (Info.Decl_Node).L2, Formals);

         if Info.Ret_Composite then
            Append (Fwd_Args, "%__ret");
            First_A := False;
         end if;
         for K in 0 .. Natural (Formals.Length) - 1 loop
            declare
               FP  : constant Formal_Param := Formals.Element (K + 1);
               FTI : constant Type_Info := Get_Type_Info (Ctx, FP.Param_Type);
               Is_O : constant Boolean := FP.Mode in An_Out_Mode | An_In_Out_Mode;
               PNm : constant String :=
                 (if Node_Valid (FP.Def_Name) and then Get_Node (FP.Def_Name).Name /= Nil_Name_Id
                  then Sanitize_Param_Ident (Name_Text (Get_Node (FP.Def_Name).Name))
                  else Pir_Emit.Img (K));
            begin
               if not First_A then
                  Append (Fwd_Args, ", ");
               end if;
               First_A := False;
               Append (Fwd_Args, "%arg_" & Pir_Emit.Img (K));
               if FP.Is_Access then
                  Append (Fwd_Args, ", %__al_" & PNm);
               elsif Is_O and then FTI.Kind = TK_Record
                 and then Has_Defaulted_Discriminants (FP.Param_Type)
               then
                  Append (Fwd_Args, ", %__con_" & PNm);
               end if;
            end;
         end loop;

         Snap := Save_Subp_State (Ctx);
         Reset_Subp_State (Ctx);
         Pir_Emit.Begin_Func (Ctx.E, Saved_E, "func " & Thunk_Sym & Sig_With_SL);
         if To_String (Ret_Pir) = "void" then
            Pir_Emit.Emit_Inst (Ctx.E, "call " & To_String (Info.Pir_Name) & "(" & To_String (Fwd_Args) & ")");
            Pir_Emit.Emit_Term (Ctx.E, "ret");
         else
            Pir_Emit.Emit_Inst (Ctx.E, "%r = call " & To_String (Info.Pir_Name) & "(" & To_String (Fwd_Args) & ")");
            Pir_Emit.Emit_Term (Ctx.E, "ret %r");
         end if;
         Pir_Emit.End_Func (Ctx.E, Saved_E);
         Restore_Subp_State (Ctx, Snap);

         return Thunk_Sym;
      end;
   end Ensure_Subp_Thunk;

   -- =========================================================================
   -- Main Subprogram Call Dispatcher
   -- =========================================================================

   function Emit_Subp_Call
     (Ctx       : in out Context;
      Call_Node : Node_Id;
      Is_Func   : Boolean) return Expr_Val
   is
      CR          : constant Node_Rec := Get_Node (Call_Node);
      Is_Call_N   : constant Boolean :=
        (CR.Elem_Kind = An_Expression and then CR.Expr_Kind = A_Function_Call)
        or else (CR.Elem_Kind = A_Statement and then CR.Stmt_Kind in A_Procedure_Call_Statement | An_Entry_Call_Statement);
      Prefix_Node : constant Node_Id := (if Is_Call_N then CR.C1 else Call_Node);
      Actuals     : constant List_Slice := (if Is_Call_N then CR.L1 else Empty_Slice);
      Res         : Expr_Val;

      function Resolve_Callee_Def return Node_Id is
         D : Node_Id := CR.Sem_Def;
      begin
         if not Node_Valid (D) and then Node_Valid (Prefix_Node) then
            D := Get_Node (Prefix_Node).Sem_Def;
         end if;
         if not Node_Valid (D) and then Node_Valid (Prefix_Node)
           and then Get_Node (Prefix_Node).Expr_Kind = A_Selected_Component
           and then Node_Valid (Get_Node (Prefix_Node).C2)
         then
            D := Get_Node (Get_Node (Prefix_Node).C2).Sem_Def;
         end if;
         return D;
      end Resolve_Callee_Def;

      Callee_Def  : constant Node_Id := Resolve_Callee_Def;
      Callee_Decl : Node_Id := (if Node_Valid (Callee_Def) then Decl_Of_Def_Name (Callee_Def) else Nil_Node_Id);
      Negate_Neq  : Boolean := False;
   begin
      -- =====================================================================
      -- Category 0: Function / Procedure Attribute Reference (T'Image, T'Truncation, T'Write, ...)
      -- =====================================================================
      if Node_Valid (Prefix_Node)
        and then Get_Node (Prefix_Node).Elem_Kind = An_Expression
        and then Get_Node (Prefix_Node).Expr_Kind = An_Attribute_Reference
      then
         if Is_Func then
            return A95_CG_Expr.Attrs.Emit_Attribute (Ctx, Call_Node);
         else
            A95_CG_Expr.Attrs.Emit_Attribute_Call_Stmt (Ctx, Prefix_Node, Actuals);
            return Res;
         end if;
      end if;

      -- =====================================================================
      -- Category 1: Indirect Call via Access-to-Subprogram (TK_Fat_Subp)
      -- =====================================================================
      declare
         Pfx_T : constant Node_Id := (if Node_Valid (Prefix_Node) then Get_Node (Prefix_Node).Sem_Type else Nil_Node_Id);
         Is_Indirect : Boolean := False;
         Acc_T       : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (Prefix_Node) and then Get_Node (Prefix_Node).Expr_Kind = An_Explicit_Dereference then
            declare
               Base_T : constant Node_Id := Get_Node (Get_Node (Prefix_Node).C1).Sem_Type;
            begin
               if Node_Valid (Base_T) and then Get_Type_Info (Ctx, Base_T).Kind = TK_Fat_Subp then
                  Is_Indirect := True;
                  Acc_T       := Base_T;
               end if;
            end;
         elsif Node_Valid (Pfx_T) and then Get_Type_Info (Ctx, Pfx_T).Kind = TK_Fat_Subp
           and then (not Node_Valid (Callee_Decl)
                     or else Get_Node (Callee_Decl).Decl_Kind not in A_Procedure_Declaration
                                                                   | A_Function_Declaration
                                                                   | A_Procedure_Body_Declaration
                                                                   | A_Function_Body_Declaration)
         then
            Is_Indirect := True;
            Acc_T       := Pfx_T;
         end if;

         if Is_Indirect then
            declare
               Fat_Node  : constant Node_Id :=
                 (if Get_Node (Prefix_Node).Expr_Kind = An_Explicit_Dereference
                  then Get_Node (Prefix_Node).C1
                  else Prefix_Node);
               Fat_Val   : constant Expr_Val := Emit_Expr (Ctx, Fat_Node);
               Full_Acc  : constant Node_Id := Full_Type_Decl (Acc_T);
               TDef      : constant Node_Id := (if Node_Valid (Full_Acc) then Get_Node (Full_Acc).C2 else Nil_Node_Id);
               Ret_T     : constant Node_Id :=
                 (if Is_Func and then Node_Valid (CR.Sem_Type) then CR.Sem_Type
                  elsif Is_Func and then Node_Valid (TDef) then Resolve_Type_Mark (Get_Node (TDef).C3)
                  else Nil_Node_Id);
               RTI       : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
               Ret_Uncon : constant Boolean := Is_Func and then (RTI.Kind = TK_Unconstrained_Array
                                                                 or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic));
               Ret_CW    : constant Boolean := Is_Func and then (RTI.Kind = TK_Class_Wide);
               Ret_Comp  : constant Boolean := Is_Func and then RTI.Kind in TK_Record | TK_Constrained_Array
                                                                          | TK_Unconstrained_Array | TK_Fat_Subp
                                                                          | TK_Class_Wide | TK_Protected;
               P0        : constant String := Pir_Emit.Next_Reg (Ctx.E, "fp0");
               P1        : constant String := Pir_Emit.Next_Reg (Ctx.E, "fp1");
               Fn_Ptr    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fnp");
               SL_Ptr    : constant String := Pir_Emit.Next_Reg (Ctx.E, "slp");
               Formals   : Formal_Vecs.Vector;
               Args_Buf  : Unbounded_String;
               Has_Args  : Boolean := False;
               Copy_Outs : Call_CopyOut_Vecs.Vector;
               Ctrl_Ptrs : Str_Vecs.Vector;
               Ret_Buf   : Unbounded_String;
               Sig_Sym   : constant String := "@__ada_isig_" & Pir_Emit.Img (Pir_Emit.Next_Sym_Id (Ctx.E));
               Sig_Body  : constant String := Build_Param_Sig
                 (Ctx        => Ctx,
                  Decl_Node  => TDef,
                  Needs_SL   => True,
                  Ret_Comp   => Ret_Comp,
                  Ret_Type   => Ret_T,
                  With_Names => False,
                  Is_C_ABI   => False);
               Ret_Pir   : constant String :=
                 (if not Is_Func or else Ret_Comp or else not Node_Valid (Ret_T) then "void"
                  elsif RTI.Kind = TK_Task then "ptr"
                  else To_String (RTI.Pir_Type));
               Call_R    : Unbounded_String;
            begin
               Pir_Emit.Add_Sig_Decl (Ctx.E, Sig_Sym, "sig " & Sig_Sym & " = " & Sig_Body);
               Pir_Emit.Emit_Inst (Ctx.E, P0 & " = field_ptr @AdaFatSubp, " & To_String (Fat_Val.Reg) & ", 0");
               Pir_Emit.Emit_Inst (Ctx.E, P1 & " = field_ptr @AdaFatSubp, " & To_String (Fat_Val.Reg) & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & P0 & ", align 8");
               Emit_Null_Check (Ctx, Fn_Ptr);
               Pir_Emit.Emit_Inst (Ctx.E, SL_Ptr & " = load.ptr " & P1 & ", align 8");

               Append (Args_Buf, SL_Ptr);
               Has_Args := True;
               if Ret_Comp then
                  Ret_Buf := To_Unbounded_String (Alloc_Return_Buffer (Ctx, Ret_T, Ret_Uncon, Ret_CW));
                  Append (Args_Buf, ", " & To_String (Ret_Buf));
               end if;

               if Node_Valid (TDef) then
                  Collect_Formals (Get_Node (TDef).L1, Formals);
                  Bind_Actuals (Formals, Actuals);
               end if;
               Marshal_Arguments (Ctx, Formals, False, Args_Buf, Has_Args, Copy_Outs, Ctrl_Ptrs);
               Emit_Indirect_Call_Or_Invoke (Ctx, Sig_Sym, Fn_Ptr, To_String (Args_Buf), Ret_Pir, Call_R);
               Emit_Call_Copy_Outs (Ctx, Copy_Outs);
               return Make_Call_Result (Ctx, Is_Func, Ret_T, Ret_Comp, Ret_Uncon, Ret_CW, To_String (Ret_Buf), To_String (Call_R));
            end;
         end if;
      end;

      if not Node_Valid (Callee_Decl) then
         return Res;
      end if;

      -- RM 6.6(6): Unwind inherited / renamed chains FIRST to reach the defining
      -- implicit "/=" synthesized from a user-defined "=" returning Boolean (since
      -- inherited "/=" copies Is_Implicit_Neq=True while pointing Sem_Decl/Sem_Extra
      -- to the parent's "/=", not to "="!).
      declare
         Probe : Node_Id := Callee_Decl;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Probe);
            declare
               PR : constant Node_Rec := Get_Node (Probe);
            begin
               if PR.Is_Part_Of_Inherited
                 and then not PR.Is_Abstract
                 and then Node_Valid (PR.Sem_Extra)
                 and then PR.Sem_Extra /= Probe
               then
                  Probe := PR.Sem_Extra;
               elsif PR.Decl_Kind = A_Function_Renaming_Declaration
                 and then Node_Valid (PR.Sem_Decl)
                 and then PR.Sem_Decl /= Probe
               then
                  Probe := PR.Sem_Decl;
               elsif PR.Is_Implicit_Neq and then Node_Valid (PR.Sem_Decl) then
                  Negate_Neq  := True;
                  Callee_Decl := PR.Sem_Decl;
                  exit;
               else
                  exit;
               end if;
            end;
         end loop;
      end;

      -- =====================================================================
      -- Category 2: Predefined RTL Direct Intrinsics / Runtime Calls
      -- =====================================================================
      declare
         Handled : Boolean := False;
         RTL_Res : Expr_Val :=
           Try_Emit_Predefined_RTL_Call (Ctx, Call_Node, Callee_Decl, Actuals, Is_Func, Handled);
      begin
         if Handled then
            if Negate_Neq and then RTL_Res.Kind = EK_Scalar then
               declare
                  Neg_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "neq");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Neg_R & " = xor.i8 " & To_String (RTL_Res.Reg) & ", 1");
                  RTL_Res.Reg := To_Unbounded_String (Neg_R);
               end;
            end if;
            return RTL_Res;
         end if;
      end;

      -- =====================================================================
      -- Category 3, 4, 5: Dispatching, Protected, and Direct Ada / C-ABI Calls
      -- =====================================================================
      declare
         Info      : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Callee_Decl);
         Prot_T    : Node_Id;
         Is_Prot   : constant Boolean := Is_Protected_Op (Info.Decl_Node, Prot_T);
         Is_Disp   : constant Boolean := CR.Is_Dispatching_Call;
         Formals   : Formal_Vecs.Vector;
         Args_Buf  : Unbounded_String;
         Has_Args  : Boolean := False;
         Copy_Outs : Call_CopyOut_Vecs.Vector;
         Ctrl_Ptrs : Str_Vecs.Vector;
         Ret_Buf   : Unbounded_String;
         Prot_Ptr  : Unbounded_String;
         Prot_Hdr  : Unbounded_String;
         Need_Lock : constant Boolean := False;
         Ret_Pir   : Unbounded_String := To_Unbounded_String ("void");
         Call_R    : Unbounded_String;
         Dummy     : Unbounded_String;
         Profile_L2 : constant List_Slice :=
           (if Get_Node (Callee_Decl).Elem_Kind = A_Declaration
              and then Get_Node (Callee_Decl).Decl_Kind in A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration
              and then List_Length (Get_Node (Callee_Decl).L2) > 0
            then Get_Node (Callee_Decl).L2
            else Get_Node (Info.Decl_Node).L2);
      begin
         if Info.Is_Function and then not Info.Ret_Composite and then Node_Valid (Info.Ret_Type) then
            declare
               RTI : constant Type_Info := Get_Type_Info (Ctx, Info.Ret_Type);
            begin
               Ret_Pir := (if RTI.Kind = TK_Task then To_Unbounded_String ("ptr") else RTI.Pir_Type);
            end;
         end if;

         -- Protected object prefix & mutex acquisition
         if Is_Prot then
            if Node_Valid (Prefix_Node) and then Get_Node (Prefix_Node).Expr_Kind = A_Selected_Component then
               Prot_Ptr := Emit_LValue (Ctx, Get_Node (Prefix_Node).C1).Reg;
            elsif Length (Ctx.Cur_Prot_Reg) > 0 then
               Prot_Ptr := Ctx.Cur_Prot_Reg;
            end if;

            if Length (Prot_Ptr) > 0 then
               Append (Args_Buf, To_String (Prot_Ptr));
               Has_Args := True;
            end if;
         elsif Info.Needs_SL and then not Info.Is_C_Import then
            Append (Args_Buf, Compute_Static_Link (Ctx, Info.Parent_Subp));
            Has_Args := True;
         end if;

         -- Composite / unconstrained-array / class-wide return buffer
         -- (Also handles PIR C ABI aggregate struct returns via parameter 0 retbuf(@Rec) -> void cc "c"!)
         declare
            Is_C_Retbuf : Boolean := False;
         begin
            if Info.Is_Function and then Info.Ret_Composite and then Info.Is_C_Import
              and then Node_Valid (Info.Ret_Type)
            then
               declare
                  RTI : constant Type_Info := Get_Type_Info (Ctx, Info.Ret_Type);
               begin
                  Is_C_Retbuf := RTI.Kind = TK_Record
                    and then Length (RTI.Pir_Type) > 0
                    and then Element (RTI.Pir_Type, 1) = '@';
               end;
            end if;
            if Info.Is_Function and then Info.Ret_Composite and then (not Info.Is_C_Import or else Is_C_Retbuf) then
               Ret_Buf := To_Unbounded_String (Alloc_Return_Buffer (Ctx, Info.Ret_Type, Info.Ret_Uncon_Arr, Info.Ret_ClassWide));
               if Has_Args then
                  Append (Args_Buf, ", ");
               end if;
               Append (Args_Buf, To_String (Ret_Buf));
               Has_Args := True;
            end if;
         end;

         -- Collect & marshal formal/actual arguments (honoring renaming formal names & defaults!)
         Collect_Formals (Profile_L2, Formals);
         Bind_Actuals (Formals, Actuals);
         Marshal_Arguments (Ctx, Formals, Info.Is_C_Import, Args_Buf, Has_Args, Copy_Outs, Ctrl_Ptrs);

         if Is_Disp and then not Ctrl_Ptrs.Is_Empty then
            -- Dispatching call through tagged vtable!
            declare
               Slot : Integer := Get_Node (Info.Decl_Node).Sem_Tag_Slot;
            begin
               if Slot < 0 then
                  declare
                     DN : constant Node_Id := First_Def_Name (Info.Decl_Node);
                  begin
                     if Node_Valid (DN) then
                        Slot := Get_Node (DN).Sem_Tag_Slot;
                     end if;
                  end;
               end if;
               if Slot < 0 then
                  Slot := 0;
               end if;

               declare
                  Tag_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtag");
                  VT_R    : Unbounded_String;
                  Slot_P  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dvp");
                  Fn_Ptr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dfn");
                  Sig_Sym : constant String := "@__ada_dsig_" & Pir_Emit.Img (Pir_Emit.Next_Sym_Id (Ctx.E));
                  Sig_Def : constant String := Build_Param_Sig
                    (Ctx        => Ctx,
                     Decl_Node  => Info.Decl_Node,
                     Needs_SL   => Info.Needs_SL,
                     Ret_Comp   => Info.Ret_Composite,
                     Ret_Type   => Info.Ret_Type,
                     With_Names => False,
                     Is_C_ABI   => False);
               begin
                  Pir_Emit.Add_Sig_Decl (Ctx.E, Sig_Sym, "sig " & Sig_Sym & " = " & Sig_Def);
                  Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & To_String (Ctrl_Ptrs.Element (1)) & ", align 8");
                  -- RM 3.9.2(16): All controlling operands in a dispatching call must have the same tag!
                  if Ctx.Enable_Checks and then Natural (Ctrl_Ptrs.Length) > 1 then
                     for CI in 2 .. Natural (Ctrl_Ptrs.Length) loop
                        declare
                           Tag_I : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtagc");
                           Neq_T : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtne");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Tag_I & " = load.ptr " & To_String (Ctrl_Ptrs.Element (CI)) & ", align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, Neq_T & " = cmp_ne.ptr " & Tag_R & ", " & Tag_I);
                           Emit_Check_Fail_If (Ctx, Neq_T, Constraint_Error_Tag (Ctx));
                        end;
                     end loop;
                  end if;
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", Tag_R, "ptr", VT_R, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, Slot_P & " = elem_ptr ptr, " & To_String (VT_R) & ", " & Pir_Emit.Img (Slot));
                  Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & Slot_P & ", align 8");
                  Emit_Indirect_Call_Or_Invoke (Ctx, Sig_Sym, Fn_Ptr, To_String (Args_Buf), To_String (Ret_Pir), Call_R);
               end;
            end;
         else
            -- Direct call (Ada or C-ABI)
            Ensure_Extern_Subp (Ctx, Info);
            Emit_Call_Or_Invoke
              (Ctx      => Ctx,
               Func_Sym => To_String (Info.Pir_Name),
               Args_Str => To_String (Args_Buf),
               Ret_Type => To_String (Ret_Pir),
               Res_Reg  => Call_R,
               Nounwind => Info.Is_C_Import);
         end if;

         -- Release protected object lock if we acquired it
         if Need_Lock then
            Pop_Cleanup (Ctx, CK_Prot_Lock);
            if not Pir_Emit.Is_Terminated (Ctx.E) then
               if Info.Is_Function then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_prot_unlock", To_String (Prot_Hdr), "void", Dummy, Nounwind => True);
               else
                  Emit_Call_Or_Invoke (Ctx, "@__ada_prot_unlock_service", To_String (Prot_Hdr), "void", Dummy, Nounwind => True);
               end if;
            end if;
         end if;

         -- Copy out scalar out / in out parameters
         Emit_Call_Copy_Outs (Ctx, Copy_Outs);

         declare
            Call_Res : Expr_Val := Make_Call_Result
              (Ctx        => Ctx,
               Is_Func    => Is_Func and then Info.Is_Function,
               Ret_Type   => Info.Ret_Type,
               Ret_Comp   => Info.Ret_Composite and then Length (Ret_Buf) > 0,
               Ret_Uncon  => Info.Ret_Uncon_Arr,
               Ret_CW     => Info.Ret_ClassWide,
               Ret_Buf    => To_String (Ret_Buf),
               Ret_Scalar => To_String (Call_R));
         begin
            if Negate_Neq and then Call_Res.Kind = EK_Scalar then
               declare
                  Neg_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "neq");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Neg_R & " = xor.i8 " & To_String (Call_Res.Reg) & ", 1");
                  Call_Res.Reg := To_Unbounded_String (Neg_R);
               end;
            end if;
            return Call_Res;
         end;
      end;
   end Emit_Subp_Call;

end A95_CG_Expr.Call;
