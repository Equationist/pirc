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
      Def_Name        : Node_Id := Nil_Node_Id;
      Param_Spec      : Node_Id := Nil_Node_Id;
      Param_Type      : Node_Id := Nil_Node_Id;
      Mode            : Asis.Mode_Kinds := A_Default_In_Mode;
      Is_Access       : Boolean := False;
      Target_Mut_Disc : Boolean := False;
      Default_E       : Node_Id := Nil_Node_Id;
      Actual_E        : Node_Id := Nil_Node_Id;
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

   -- Ambient controlling tag propagated from an enclosing dispatching call into
   -- tag-indeterminate controlling operand calls (RM 3.9.2(17)-(19)).
   Ambient_Disp_Tag : Unbounded_String := Null_Unbounded_String;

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
            PT_Raw : constant Node_Id := Resolve_Type_Mark (PSR.C1);
            PT     : constant Node_Id :=
              (if Node_Valid (PT_Raw)
                 and then Get_Node (PT_Raw).Decl_Kind /= A_Formal_Type_Declaration
               then PT_Raw
               elsif Node_Valid (PSR.Sem_Type) then PSR.Sem_Type
               else PT_Raw);
         begin
            for J in 1 .. List_Length (PSR.L1) loop
               Formals.Append
                 ((Def_Name        => List_Item (PSR.L1, J),
                   Param_Spec      => PS,
                   Param_Type      => PT,
                   Mode            => PSR.Mode_Kind,
                   Is_Access       => (PSR.Trait_Kind = An_Access_Definition_Trait),
                   Target_Mut_Disc => False,
                   Default_E       => PSR.C2,
                   Actual_E        => Nil_Node_Id));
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

   function Formal_Effective_Type (FP : Formal_Param) return Node_Id is
   begin
      if not Node_Valid (FP.Param_Type) then
         return Nil_Node_Id;
      end if;
      if FP.Is_Access and then Is_Access_To_Object (FP.Param_Type) then
         return Designated_Type (FP.Param_Type);
      end if;
      return FP.Param_Type;
   end Formal_Effective_Type;

   function Formal_Is_Controlling (FP : Formal_Param; Ctrl_T : Node_Id) return Boolean is
      Eff_T : constant Node_Id := Formal_Effective_Type (FP);
   begin
      return Node_Valid (Ctrl_T)
        and then Node_Valid (Eff_T)
        and then Is_Tagged (Eff_T)
        and then not Is_Class_Wide (Eff_T)
        and then Full_Type_Decl (Base_Type_Decl (Eff_T)) = Ctrl_T;
   end Formal_Is_Controlling;

   -- RM 3.9.2(2) / RM 3.2.3: Determine the unique specific tagged type for which
   -- Subp_Decl is a primitive dispatching operation (or Nil_Node_Id if none).
   function Find_Subp_Controlling_Type
     (Ctx         : Context;
      Subp_Decl   : Node_Id;
      Callee_Decl : Node_Id;
      Formals     : Formal_Vecs.Vector;
      Is_Func     : Boolean;
      Ret_Type    : Node_Id) return Node_Id
   is
      function Candidate_Matches_Primitives (FT : Node_Id) return Boolean is
      begin
         if Ctx.Sem /= null and then Node_Valid (FT) and then Has_Sem (FT) then
            for P of Get_Sem (Ctx.Sem.all, FT).Primitives loop
               if P = Subp_Decl or else P = Callee_Decl then
                  return True;
               end if;
            end loop;
         end if;
         return False;
      end Candidate_Matches_Primitives;

      function Candidate_Same_Region (FT : Node_Id) return Boolean is
      begin
         if not Node_Valid (FT) or else not Node_Valid (Subp_Decl) then
            return False;
         end if;
         declare
            FT_Par : constant Node_Id := Get_Node (FT).Parent;
            SD_Par : constant Node_Id := Get_Node (Subp_Decl).Parent;
         begin
            return Node_Valid (FT_Par) and then FT_Par = SD_Par;
         end;
      end Candidate_Same_Region;
   begin
      if not Node_Valid (Subp_Decl) then
         return Nil_Node_Id;
      end if;

      -- Pass 1: exact match via Sem Primitives table
      for K in 1 .. Natural (Formals.Length) loop
         declare
            Eff_T : constant Node_Id := Formal_Effective_Type (Formals.Element (K));
         begin
            if Node_Valid (Eff_T) and then Is_Tagged (Eff_T) and then not Is_Class_Wide (Eff_T) then
               declare
                  FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Eff_T));
               begin
                  if Candidate_Matches_Primitives (FT) then
                     return FT;
                  end if;
               end;
            end if;
         end;
      end loop;
      if Is_Func and then Node_Valid (Ret_Type) and then Is_Tagged (Ret_Type) and then not Is_Class_Wide (Ret_Type) then
         declare
            FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Ret_Type));
         begin
            if Candidate_Matches_Primitives (FT) then
               return FT;
            end if;
         end;
      end if;

      -- Pass 2: fallback via same declarative region (RM 3.2.3(2))
      for K in 1 .. Natural (Formals.Length) loop
         declare
            Eff_T : constant Node_Id := Formal_Effective_Type (Formals.Element (K));
         begin
            if Node_Valid (Eff_T) and then Is_Tagged (Eff_T) and then not Is_Class_Wide (Eff_T) then
               declare
                  FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Eff_T));
               begin
                  if Candidate_Same_Region (FT) then
                     return FT;
                  end if;
               end;
            end if;
         end;
      end loop;
      if Is_Func and then Node_Valid (Ret_Type) and then Is_Tagged (Ret_Type) and then not Is_Class_Wide (Ret_Type) then
         declare
            FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Ret_Type));
         begin
            if Candidate_Same_Region (FT) then
               return FT;
            end if;
         end;
      end if;

      return Nil_Node_Id;
   end Find_Subp_Controlling_Type;

   -- RM 3.9.2(5): True if actual expression E is dynamically tagged (class-wide,
   -- access to class-wide, or a dispatching function call with controlling result).
   function Is_Expr_Dynamically_Tagged (E : Node_Id; Ctrl_T : Node_Id) return Boolean is
      Cur : Node_Id := E;
   begin
      while Node_Valid (Cur)
        and then Get_Node (Cur).Elem_Kind = An_Expression
        and then Get_Node (Cur).Expr_Kind = A_Parenthesized_Expression
      loop
         Cur := Get_Node (Cur).C1;
      end loop;
      if not Node_Valid (Cur) then
         return False;
      end if;
      declare
         ER : constant Node_Rec := Get_Node (Cur);
      begin
         if Node_Valid (ER.Sem_Type) then
            if Is_Class_Wide (ER.Sem_Type) then
               return True;
            end if;
            if Is_Access_To_Object (ER.Sem_Type)
              and then Node_Valid (Designated_Type (ER.Sem_Type))
              and then Is_Class_Wide (Designated_Type (ER.Sem_Type))
            then
               return True;
            end if;
         end if;
         if ER.Elem_Kind = An_Expression
           and then ER.Expr_Kind = A_Function_Call
           and then ER.Is_Dispatching_Call
           and then Node_Valid (Ctrl_T)
           and then Node_Valid (ER.Sem_Type)
           and then Is_Tagged (ER.Sem_Type)
           and then not Is_Class_Wide (ER.Sem_Type)
           and then Full_Type_Decl (Base_Type_Decl (ER.Sem_Type)) = Ctrl_T
         then
            return True;
         end if;
      end;
      return False;
   end Is_Expr_Dynamically_Tagged;

   -- RM 3.9.2(6): True if actual expression E is a tag-indeterminate call to a
   -- primitive function with controlling result Ctrl_T (all controlling operands,
   -- if any, are themselves tag-indeterminate).
   function Is_Tag_Indet_Expr
     (Ctx    : Context;
      E      : Node_Id;
      Ctrl_T : Node_Id;
      Depth  : Natural := 0) return Boolean
   is
      Cur : Node_Id := E;
   begin
      if not Node_Valid (Ctrl_T) or else Depth > 12 then
         return False;
      end if;
      while Node_Valid (Cur)
        and then Get_Node (Cur).Elem_Kind = An_Expression
        and then Get_Node (Cur).Expr_Kind = A_Parenthesized_Expression
      loop
         Cur := Get_Node (Cur).C1;
      end loop;
      if not Node_Valid (Cur) or else Get_Node (Cur).Elem_Kind /= An_Expression then
         return False;
      end if;
      declare
         ER     : constant Node_Rec := Get_Node (Cur);
         Is_FC  : constant Boolean := (ER.Expr_Kind = A_Function_Call);
         Pfx    : constant Node_Id := (if Is_FC then ER.C1 else Cur);
         Args   : constant List_Slice := (if Is_FC then ER.L1 else Empty_Slice);
         D      : Node_Id := ER.Sem_Def;
         FD     : Node_Id;
         F_Ret  : Node_Id;
         F_Slot : Integer := -1;
      begin
         if not Is_FC and then ER.Expr_Kind not in An_Identifier | A_Selected_Component then
            return False;
         end if;
         if ER.Is_Dispatching_Call then
            return False;
         end if;
         if not Node_Valid (D) and then Node_Valid (Pfx) then
            D := Get_Node (Pfx).Sem_Def;
         end if;
         if not Node_Valid (D) and then Node_Valid (Pfx)
           and then Get_Node (Pfx).Expr_Kind = A_Selected_Component
           and then Node_Valid (Get_Node (Pfx).C2)
         then
            D := Get_Node (Get_Node (Pfx).C2).Sem_Def;
         end if;
         if not Node_Valid (D) then
            return False;
         end if;
         FD := Decl_Of_Def_Name (D);
         if not Node_Valid (FD)
           or else Get_Node (FD).Elem_Kind /= A_Declaration
           or else Get_Node (FD).Decl_Kind not in
             A_Function_Declaration | A_Function_Body_Declaration | A_Function_Renaming_Declaration
         then
            return False;
         end if;
         F_Ret := Get_Node (FD).Sem_Type;
         if not Node_Valid (F_Ret) and then Node_Valid (Get_Node (FD).C3) then
            F_Ret := Resolve_Type_Mark (Get_Node (FD).C3);
         end if;
         if not Node_Valid (F_Ret)
           or else not Is_Tagged (F_Ret)
           or else Is_Class_Wide (F_Ret)
           or else Full_Type_Decl (Base_Type_Decl (F_Ret)) /= Ctrl_T
         then
            return False;
         end if;
         F_Slot := Get_Node (FD).Sem_Tag_Slot;
         if F_Slot < 0 then
            F_Slot := Get_Node (D).Sem_Tag_Slot;
         end if;
         declare
            Sub_Formals : Formal_Vecs.Vector;
            Sub_Ctrl    : Node_Id;
         begin
            Collect_Formals (Get_Node (FD).L2, Sub_Formals);
            Sub_Ctrl := Find_Subp_Controlling_Type (Ctx, FD, FD, Sub_Formals, True, F_Ret);
            if F_Slot < 0 and then Sub_Ctrl /= Ctrl_T then
               return False;
            end if;
            if Is_FC then
               Bind_Actuals (Sub_Formals, Args);
            end if;
            for K in 1 .. Natural (Sub_Formals.Length) loop
               declare
                  SFP : constant Formal_Param := Sub_Formals.Element (K);
               begin
                  if Formal_Is_Controlling (SFP, Ctrl_T) then
                     if not Is_Tag_Indet_Expr (Ctx, Effective_Actual (SFP), Ctrl_T, Depth + 1) then
                        return False;
                     end if;
                  end if;
               end;
            end loop;
            return True;
         end;
      end;
   end Is_Tag_Indet_Expr;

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

   function Make_Str_Slice
     (Ctx     : in out Context;
      Ptr_Reg : String;
      Len_I32 : String;
      Is_Wide : Boolean := False) return Expr_Val
   is
      Str_T : constant Node_Id :=
        (if Ctx.Sem /= null then
           (if Is_Wide then Ctx.Sem.Std.Wide_String_Decl else Ctx.Sem.Std.String_Decl)
         else Nil_Node_Id);
      Len64 : constant String := Emit_Widen_To_I64 (Ctx, Len_I32, "i32", False);
      One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "s1");
      Res   : Expr_Val;
   begin
      Res.Kind           := EK_Slice;
      Res.Reg            := To_Unbounded_String (Ptr_Reg);
      Res.Ada_Type       := Str_T;
      Res.Pir_Type       := To_Unbounded_String ("ptr");
      Res.Align          := (if Is_Wide then 2 else 1);
      Res.NDims          := 1;
      Res.First_Regs (1) := To_Unbounded_String (One64);
      Res.Last_Regs (1)  := To_Unbounded_String (Len64);
      return Res;
   end Make_Str_Slice;

   function Emit_Byte_Len (Ctx : in out Context; Char_Len64 : String; Is_Wide : Boolean) return String is
   begin
      if not Is_Wide then
         return Char_Len64;
      end if;
      declare
         B : constant String := Pir_Emit.Next_Reg (Ctx.E, "wbl");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B & " = shl.i64 " & Char_Len64 & ", 1");
         return B;
      end;
   end Emit_Byte_Len;

   function Emit_Char_Ptr (Ctx : in out Context; Base_Ptr, Char_Idx64 : String; Is_Wide : Boolean) return String is
      Off : constant String := Emit_Byte_Len (Ctx, Char_Idx64, Is_Wide);
      P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cp");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, P & " = ptr_add.i64 " & Base_Ptr & ", " & Off);
      return P;
   end Emit_Char_Ptr;

   procedure Emit_Char_Fill
     (Ctx     : in out Context;
      Dst_Ptr : String;
      Ch_Reg  : String;
      Cnt64   : String;
      Is_Wide : Boolean)
   is
   begin
      if not Is_Wide then
         Pir_Emit.Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", " & Ch_Reg & ", " & Cnt64 & ", align 1");
         return;
      end if;
      declare
         Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "wf_lp");
         Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "wf_bd");
         Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "wf_dn");
         Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "wfi");
         Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "wfc");
         EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wfp");
         Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "wfo");
         Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "wfn");
      begin
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
         Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
         Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Cnt64);
         Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
         Pir_Emit.Emit_Label (Ctx.E, Bd);
         Pir_Emit.Emit_Inst (Ctx.E, Off & " = shl.i64 " & Idx & ", 1");
         Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & Dst_Ptr & ", " & Off);
         Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & Ch_Reg & ", " & EP & ", align 2");
         Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
         Pir_Emit.Emit_Label (Ctx.E, Dn);
      end;
   end Emit_Char_Fill;

   procedure Get_Str_Ptr_Len64
     (Ctx     : in out Context;
      SV      : Expr_Val;
      Ptr_Reg : out Unbounded_String;
      Len64   : out Unbounded_String)
   is
      F64 : Unbounded_String;
      L64 : Unbounded_String;
   begin
      Ptr_Reg := (if Length (SV.Reg) > 0 then SV.Reg else To_Unbounded_String ("null"));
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
      Going_I32   : String;
      Is_Wide     : Boolean := False) return String
   is
      CTy    : constant String := (if Is_Wide then "i16" else "i8");
      CAl    : constant String := (if Is_Wide then "2" else "1");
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
      declare
         SP_I : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, IJ, Is_Wide);
         PP_J : constant String := Emit_Char_Ptr (Ctx, Pat_Ptr, J_R, Is_Wide);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load." & CTy & " " & SP_I & ", align " & CAl);
         Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load." & CTy & " " & PP_J & ", align " & CAl);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, Eq   & " = cmp_eq." & CTy & " " & B1 & ", " & B2);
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
      Pat_Len64 : String;
      Is_Wide   : Boolean := False) return String
   is
      CTy    : constant String := (if Is_Wide then "i16" else "i8");
      CAl    : constant String := (if Is_Wide then "2" else "1");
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
      declare
         SP_I : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, IJ, Is_Wide);
         PP_J : constant String := Emit_Char_Ptr (Ctx, Pat_Ptr, J_R, Is_Wide);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load." & CTy & " " & SP_I & ", align " & CAl);
         Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load." & CTy & " " & PP_J & ", align " & CAl);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, Eq   & " = cmp_eq." & CTy & " " & B1 & ", " & B2);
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
     (Ctx     : in out Context;
      LP      : String;
      LL64    : String;
      RP      : String;
      RL64    : String;
      Op_Low  : String;
      Is_Wide : Boolean := False) return String
   is
      CTy   : constant String := (if Is_Wide then "i16" else "i8");
      CAl   : constant String := (if Is_Wide then "2" else "1");
      MinL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "scmin");
      LoopL : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_lp");
      Bd    : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_bd");
      DiffL : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_df");
      EndL  : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_en");
      Done  : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_dn");
      Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sci");
      Cnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "scc");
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
      declare
         P1 : constant String := Emit_Char_Ptr (Ctx, LP, Idx, Is_Wide);
         P2 : constant String := Emit_Char_Ptr (Ctx, RP, Idx, Is_Wide);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load." & CTy & " " & P1 & ", align " & CAl);
         Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load." & CTy & " " & P2 & ", align " & CAl);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, Ne  & " = cmp_ne." & CTy & " " & B1 & ", " & B2);
      Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Ne & ", " & DiffL & "(" & B1 & ", " & B2 & "), " & LoopL & "(" & Nxt & ")");
      Pir_Emit.Emit_Label (Ctx.E, DiffL, D1 & ": " & CTy & ", " & D2 & ": " & CTy);
      if Op_Low = """=""" then
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(0)");
      elsif Op_Low = """<""" or else Op_Low = """<=""" then
         Pir_Emit.Emit_Inst (Ctx.E, DR & " = cmp_lt_u." & CTy & " " & D1 & ", " & D2);
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & DR & ")");
      else
         Pir_Emit.Emit_Inst (Ctx.E, DR & " = cmp_gt_u." & CTy & " " & D1 & ", " & D2);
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
      Out_L64 : out Unbounded_String;
      Is_Wide : Boolean := False)
   is
      -- Side: 0=Left, 1=Right, 2=Both
      CTy  : constant String := (if Is_Wide then "i16" else "i8");
      CAl  : constant String := (if Is_Wide then "2" else "1");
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
      B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tb1");
      Sp1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ts1");
      NL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tnl");
      C3   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc3");
      C4   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc4");
      RM1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "trm");
      B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tb2");
      Sp2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ts2");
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
      declare
         P1 : constant String := Emit_Char_Ptr (Ctx, SP, I_L, Is_Wide);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load." & CTy & " " & P1 & ", align " & CAl);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, Sp1 & " = cmp_eq." & CTy & " " & B1 & ", 32");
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
      declare
         P2 : constant String := Emit_Char_Ptr (Ctx, SP, RM1, Is_Wide);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load." & CTy & " " & P2 & ", align " & CAl);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, Sp2 & " = cmp_eq." & CTy & " " & B2 & ", 32");
      Pir_Emit.Emit_Term (Ctx.E, "br " & Sp2 & ", " & R_Lp & "(" & RM1 & "), " & R_Dn & "(" & I_R & ")");
      Pir_Emit.Emit_Label (Ctx.E, R_Dn, I_R2 & ": i64");
      Out_Ptr := To_Unbounded_String (Emit_Char_Ptr (Ctx, SP, I_L2, Is_Wide));
      Pir_Emit.Emit_Inst (Ctx.E, OutL & " = sub.i64 " & I_R2 & ", " & I_L2);
      Out_L64 := To_Unbounded_String (OutL);
   end Emit_Str_Trim;

   function Ensure_File_Stream_Tag (Ctx : in out Context; Is_Text : Boolean) return String is
      Pfx      : constant String := (if Is_Text then "@__ada_tio_stream" else "@__ada_sio_stream");
      Tag_Sym  : constant String := Pfx & "_tag";
      VT_Sym   : constant String := Pfx & "_vt";
      Anc_Sym  : constant String := Pfx & "_anc";
      Nm_Sym   : constant String := Pfx & "_nm";
      Read_Fn  : constant String := Pfx & "_read";
      Write_Fn : constant String := Pfx & "_write";
      Saved    : Pir_Emit.Func_Buffer;
   begin
      if Pir_Emit.Has_Symbol (Ctx.E, Tag_Sym) then
         return Tag_Sym;
      end if;

      -- Emit Read (%s: ptr, %desc: ptr, %last: ptr) -> void cc "c"
      Pir_Emit.Begin_Func (Ctx.E, Saved, "func " & Read_Fn & "(%s: ptr, %desc: ptr, %last: ptr) -> void cc ""c""");
      Pir_Emit.Emit_Inst (Ctx.E, "%fp = ptr_add.i64 %s, 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%fh = load.i64 %fp, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%dp = load.ptr %desc, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%p1 = ptr_add.i64 %desc, 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%f = load.i64 %p1, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%p2 = ptr_add.i64 %desc, 16");
      Pir_Emit.Emit_Inst (Ctx.E, "%l = load.i64 %p2, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%d = sub.i64 %l, %f");
      Pir_Emit.Emit_Inst (Ctx.E, "%n1 = add.i64 %d, 1");
      Pir_Emit.Emit_Inst (Ctx.E, "%len = max_s.i64 %n1, 0");
      if Is_Text then
         Pir_Emit.Emit_Term (Ctx.E, "jmp .lp(0)");
         Pir_Emit.Emit_Label (Ctx.E, ".lp", "%i: i64");
         Pir_Emit.Emit_Inst (Ctx.E, "%c = cmp_lt_s.i64 %i, %len");
         Pir_Emit.Emit_Term (Ctx.E, "br %c, .bd, .dn");
         Pir_Emit.Emit_Label (Ctx.E, ".bd");
         Pir_Emit.Emit_Inst (Ctx.E, "%ch = call @__ada_tio_get_immediate(%fh)");
         Pir_Emit.Emit_Inst (Ctx.E, "%b = trunc.i8 %ch");
         Pir_Emit.Emit_Inst (Ctx.E, "%ep = ptr_add.i64 %dp, %i");
         Pir_Emit.Emit_Inst (Ctx.E, "store.i8 %b, %ep, align 1");
         Pir_Emit.Emit_Inst (Ctx.E, "%ni = add.i64 %i, 1");
         Pir_Emit.Emit_Term (Ctx.E, "jmp .lp(%ni)");
         Pir_Emit.Emit_Label (Ctx.E, ".dn");
         Pir_Emit.Emit_Inst (Ctx.E, "%a1 = add.i64 %f, %len");
         Pir_Emit.Emit_Inst (Ctx.E, "%ol = sub.i64 %a1, 1");
         Pir_Emit.Emit_Inst (Ctx.E, "store.i64 %ol, %last, align 8");
         Pir_Emit.Emit_Term (Ctx.E, "ret");
      else
         Pir_Emit.Emit_Inst (Ctx.E, "%ec = call @__ada_bio_eof(%fh)");
         Pir_Emit.Emit_Inst (Ctx.E, "%cur = call @__ada_bio_index(%fh)");
         Pir_Emit.Emit_Inst (Ctx.E, "%sz = call @__ada_bio_size(%fh)");
         Pir_Emit.Emit_Inst (Ctx.E, "%c0 = sub.i64 %cur, 1");
         Pir_Emit.Emit_Inst (Ctx.E, "%r0 = sub.i64 %sz, %c0");
         Pir_Emit.Emit_Inst (Ctx.E, "%rem = max_s.i64 %r0, 0");
         Pir_Emit.Emit_Inst (Ctx.E, "%nr = min_s.i64 %len, %rem");
         Pir_Emit.Emit_Inst (Ctx.E, "%has = cmp_gt_s.i64 %nr, 0");
         Pir_Emit.Emit_Term (Ctx.E, "br %has, .rd, .dn");
         Pir_Emit.Emit_Label (Ctx.E, ".rd");
         Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_bio_read(%fh, %dp, %nr, 0)");
         Pir_Emit.Emit_Term (Ctx.E, "jmp .dn");
         Pir_Emit.Emit_Label (Ctx.E, ".dn");
         Pir_Emit.Emit_Inst (Ctx.E, "%a1 = add.i64 %f, %nr");
         Pir_Emit.Emit_Inst (Ctx.E, "%ol = sub.i64 %a1, 1");
         Pir_Emit.Emit_Inst (Ctx.E, "store.i64 %ol, %last, align 8");
         Pir_Emit.Emit_Term (Ctx.E, "ret");
      end if;
      Pir_Emit.End_Func (Ctx.E, Saved);

      -- Emit Write (%s: ptr, %desc: ptr) -> void cc "c"
      Pir_Emit.Begin_Func (Ctx.E, Saved, "func " & Write_Fn & "(%s: ptr, %desc: ptr) -> void cc ""c""");
      Pir_Emit.Emit_Inst (Ctx.E, "%fp = ptr_add.i64 %s, 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%fh = load.i64 %fp, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%dp = load.ptr %desc, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%p1 = ptr_add.i64 %desc, 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%f = load.i64 %p1, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%p2 = ptr_add.i64 %desc, 16");
      Pir_Emit.Emit_Inst (Ctx.E, "%l = load.i64 %p2, align 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%d = sub.i64 %l, %f");
      Pir_Emit.Emit_Inst (Ctx.E, "%n1 = add.i64 %d, 1");
      Pir_Emit.Emit_Inst (Ctx.E, "%len = max_s.i64 %n1, 0");
      if Is_Text then
         Pir_Emit.Emit_Term (Ctx.E, "jmp .wlp(0)");
         Pir_Emit.Emit_Label (Ctx.E, ".wlp", "%wi: i64");
         Pir_Emit.Emit_Inst (Ctx.E, "%wc = cmp_lt_s.i64 %wi, %len");
         Pir_Emit.Emit_Term (Ctx.E, "br %wc, .wbd, .wdn");
         Pir_Emit.Emit_Label (Ctx.E, ".wbd");
         Pir_Emit.Emit_Inst (Ctx.E, "%wep = ptr_add.i64 %dp, %wi");
         Pir_Emit.Emit_Inst (Ctx.E, "%wb = load.i8 %wep, align 1");
         Pir_Emit.Emit_Inst (Ctx.E, "%w32 = zext.i32 %wb");
         Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_tio_put_char(%fh, %w32)");
         Pir_Emit.Emit_Inst (Ctx.E, "%wn = add.i64 %wi, 1");
         Pir_Emit.Emit_Term (Ctx.E, "jmp .wlp(%wn)");
         Pir_Emit.Emit_Label (Ctx.E, ".wdn");
      else
         Pir_Emit.Emit_Inst (Ctx.E, "call @__ada_bio_write(%fh, %dp, %len, 0)");
      end if;
      Pir_Emit.Emit_Term (Ctx.E, "ret");
      Pir_Emit.End_Func (Ctx.E, Saved);

      Pir_Emit.Add_Data_Decl (Ctx.E, Nm_Sym, Nm_Sym & " = data align 1 { """ &
        (if Is_Text then "ADA.TEXT_IO.TEXT_STREAMS.STREAM_TYPE" else "ADA.STREAMS.STREAM_IO.STREAM_TYPE") & """, 0 }");
      Pir_Emit.Add_Data_Decl (Ctx.E, VT_Sym, VT_Sym & " = data align 8 { ptr " & Read_Fn & ", ptr " & Write_Fn & " }");
      Pir_Emit.Add_Data_Decl (Ctx.E, Anc_Sym, Anc_Sym & " = data align 8 { ptr " & Tag_Sym & " }");
      Pir_Emit.Add_Data_Decl
        (Ctx.E, Tag_Sym,
         Tag_Sym & " = data align 8 { ptr " & Nm_Sym & ", ptr " & Nm_Sym
         & ", ptr null, i32 0, i32 2, i64 16, ptr " & Anc_Sym & ", ptr " & VT_Sym & " }");
      return Tag_Sym;
   end Ensure_File_Stream_Tag;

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

   -- Helper for Ada.Strings.Wide_Maps.Wide_Character_Set ({ Data : i64 }):
   --   Data = 0      => Null_Set
   --   Data in 1..12 => Ada.Strings.Wide_Maps.Wide_Constants predefined set
   --   Data > 12     => heap pointer to [65536 x i8] membership table
   function Ensure_Wide_Set_In_Helper (Ctx : in out Context) return String is
      Fn_Sym  : constant String := "@__ada_wset_in";
      Tbl_Sym : constant String := "@__ada_wconst_sets";
      Saved   : Pir_Emit.Func_Buffer;
   begin
      if Pir_Emit.Has_Symbol (Ctx.E, Fn_Sym) then
         return Fn_Sym;
      end if;

      declare
         Buf : Unbounded_String := To_Unbounded_String ("weak " & Tbl_Sym & " = data align 1 { ");
         First_Item : Boolean := True;
         function In_Const_Set (Id : Positive; C : Natural) return Natural is
            Is_Low : constant Boolean := (C in 97 .. 122 | 223 .. 246 | 248 .. 255);
            Is_Upp : constant Boolean := (C in 65 .. 90 | 192 .. 214 | 216 .. 222);
            Is_Dig : constant Boolean := (C in 48 .. 57);
            Is_Grp : constant Boolean := (C in 32 .. 126 | 160 .. 255);
         begin
            case Id is
               when 1 => return (if C in 0 .. 31 | 127 .. 159 then 1 else 0); -- Control_Set
               when 2 => return (if Is_Grp then 1 else 0);                    -- Graphic_Set
               when 3 => return (if Is_Low or else Is_Upp then 1 else 0);     -- Letter_Set
               when 4 => return (if Is_Low then 1 else 0);                    -- Lower_Set
               when 5 => return (if Is_Upp then 1 else 0);                    -- Upper_Set
               when 6 =>                                                      -- Basic_Set
                  return (if C in 65 .. 90 | 97 .. 122 | 198 | 208 | 222 | 223 | 230 | 240 | 254
                          then 1 else 0);
               when 7 => return (if Is_Dig then 1 else 0);                    -- Decimal_Digit_Set
               when 8 =>                                                      -- Hexadecimal_Digit_Set
                  return (if Is_Dig or else C in 65 .. 70 | 97 .. 102 then 1 else 0);
               when 9 => return (if Is_Low or else Is_Upp or else Is_Dig then 1 else 0); -- Alphanumeric_Set
               when 10 =>                                                     -- Special_Set
                  return (if Is_Grp and then not (Is_Low or else Is_Upp or else Is_Dig) then 1 else 0);
               when 11 => return (if C <= 127 then 1 else 0);                 -- ISO_646_Set
               when others => return 1;                                       -- Character_Set (0..255)
            end case;
         end In_Const_Set;
      begin
         for Id in 1 .. 12 loop
            for C in 0 .. 255 loop
               if not First_Item then
                  Append (Buf, ", ");
               end if;
               First_Item := False;
               Append (Buf, "i8 " & Pir_Emit.Img (In_Const_Set (Id, C)));
            end loop;
         end loop;
         Append (Buf, " }");
         Pir_Emit.Add_Data_Decl (Ctx.E, Tbl_Sym, To_String (Buf));
      end;

      Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Fn_Sym & "(%data: i64, %ch: i16) -> i8 cc ""c""");
      Pir_Emit.Emit_Inst (Ctx.E, "%isz = cmp_eq.i64 %data, 0");
      Pir_Emit.Emit_Term (Ctx.E, "br %isz, .ret0, .chk_c");
      Pir_Emit.Emit_Label (Ctx.E, ".chk_c");
      Pir_Emit.Emit_Inst (Ctx.E, "%c64 = zext.i64 %ch");
      Pir_Emit.Emit_Inst (Ctx.E, "%isc = cmp_le_u.i64 %data, 12");
      Pir_Emit.Emit_Term (Ctx.E, "br %isc, .const_s, .heap_s");
      Pir_Emit.Emit_Label (Ctx.E, ".const_s");
      Pir_Emit.Emit_Inst (Ctx.E, "%in256 = cmp_lt_u.i64 %c64, 256");
      Pir_Emit.Emit_Term (Ctx.E, "br %in256, .const_lu, .ret0");
      Pir_Emit.Emit_Label (Ctx.E, ".const_lu");
      Pir_Emit.Emit_Inst (Ctx.E, "%id0 = sub.i64 %data, 1");
      Pir_Emit.Emit_Inst (Ctx.E, "%row = shl.i64 %id0, 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%idx = add.i64 %row, %c64");
      Pir_Emit.Emit_Inst (Ctx.E, "%tbl = addr " & Tbl_Sym);
      Pir_Emit.Emit_Inst (Ctx.E, "%cp = ptr_add.i64 %tbl, %idx");
      Pir_Emit.Emit_Inst (Ctx.E, "%cb = load.i8 %cp, align 1");
      Pir_Emit.Emit_Term (Ctx.E, "ret %cb");
      Pir_Emit.Emit_Label (Ctx.E, ".heap_s");
      Pir_Emit.Emit_Inst (Ctx.E, "%hp = inttoptr.ptr %data");
      Pir_Emit.Emit_Inst (Ctx.E, "%ep = ptr_add.i64 %hp, %c64");
      Pir_Emit.Emit_Inst (Ctx.E, "%hb = load.i8 %ep, align 1");
      Pir_Emit.Emit_Inst (Ctx.E, "%hr = cmp_ne.i8 %hb, 0");
      Pir_Emit.Emit_Term (Ctx.E, "ret %hr");
      Pir_Emit.Emit_Label (Ctx.E, ".ret0");
      Pir_Emit.Emit_Inst (Ctx.E, "%z = const.i8 0");
      Pir_Emit.Emit_Term (Ctx.E, "ret %z");
      Pir_Emit.End_Func (Ctx.E, Saved);
      return Fn_Sym;
   end Ensure_Wide_Set_In_Helper;

   -- Helper for Ada.Strings.Wide_Maps.Wide_Character_Mapping ({ Data : i64 }):
   --   Data = 0     => Identity
   --   Data in 1..3 => Lower_Case_Map, Upper_Case_Map, Basic_Map
   --   Data > 3     => heap pointer to [65536 x i16] mapping table
   function Ensure_Wide_Map_Val_Helper (Ctx : in out Context) return String is
      Fn_Sym  : constant String := "@__ada_wmap_val";
      Tbl_Sym : constant String := "@__ada_wconst_maps";
      Saved   : Pir_Emit.Func_Buffer;
   begin
      if Pir_Emit.Has_Symbol (Ctx.E, Fn_Sym) then
         return Fn_Sym;
      end if;

      declare
         Buf : Unbounded_String := To_Unbounded_String ("weak " & Tbl_Sym & " = data align 1 { ");
         First_Item : Boolean := True;
         function Map_Const_Char (Id : Positive; C : Natural) return Natural is
         begin
            case Id is
               when 1 => -- Lower_Case_Map
                  if C in 65 .. 90 | 192 .. 214 | 216 .. 222 then
                     return C + 32;
                  end if;
                  return C;
               when 2 => -- Upper_Case_Map
                  if C in 97 .. 122 | 224 .. 246 | 248 .. 254 then
                     return C - 32;
                  end if;
                  return C;
               when others => -- Basic_Map
                  case C is
                     when 192 .. 197 => return 65;
                     when 199        => return 67;
                     when 200 .. 203 => return 69;
                     when 204 .. 207 => return 73;
                     when 209        => return 78;
                     when 210 .. 214 => return 79;
                     when 216        => return 79;
                     when 217 .. 220 => return 85;
                     when 221        => return 89;
                     when 224 .. 229 => return 97;
                     when 231        => return 99;
                     when 232 .. 235 => return 101;
                     when 236 .. 239 => return 105;
                     when 241        => return 110;
                     when 242 .. 246 => return 111;
                     when 248        => return 111;
                     when 249 .. 252 => return 117;
                     when 253 | 255  => return 121;
                     when others     => return C;
                  end case;
            end case;
         end Map_Const_Char;
      begin
         for Id in 1 .. 3 loop
            for C in 0 .. 255 loop
               if not First_Item then
                  Append (Buf, ", ");
               end if;
               First_Item := False;
               Append (Buf, "i8 " & Pir_Emit.Img (Map_Const_Char (Id, C)));
            end loop;
         end loop;
         Append (Buf, " }");
         Pir_Emit.Add_Data_Decl (Ctx.E, Tbl_Sym, To_String (Buf));
      end;

      Pir_Emit.Begin_Func (Ctx.E, Saved, "weak func " & Fn_Sym & "(%data: i64, %ch: i16) -> i16 cc ""c""");
      Pir_Emit.Emit_Inst (Ctx.E, "%isz = cmp_eq.i64 %data, 0");
      Pir_Emit.Emit_Term (Ctx.E, "br %isz, .ret_id, .chk_c");
      Pir_Emit.Emit_Label (Ctx.E, ".chk_c");
      Pir_Emit.Emit_Inst (Ctx.E, "%c64 = zext.i64 %ch");
      Pir_Emit.Emit_Inst (Ctx.E, "%isc = cmp_le_u.i64 %data, 3");
      Pir_Emit.Emit_Term (Ctx.E, "br %isc, .const_m, .heap_m");
      Pir_Emit.Emit_Label (Ctx.E, ".const_m");
      Pir_Emit.Emit_Inst (Ctx.E, "%in256 = cmp_lt_u.i64 %c64, 256");
      Pir_Emit.Emit_Term (Ctx.E, "br %in256, .const_lu, .ret_id");
      Pir_Emit.Emit_Label (Ctx.E, ".const_lu");
      Pir_Emit.Emit_Inst (Ctx.E, "%id0 = sub.i64 %data, 1");
      Pir_Emit.Emit_Inst (Ctx.E, "%row = shl.i64 %id0, 8");
      Pir_Emit.Emit_Inst (Ctx.E, "%idx = add.i64 %row, %c64");
      Pir_Emit.Emit_Inst (Ctx.E, "%tbl = addr " & Tbl_Sym);
      Pir_Emit.Emit_Inst (Ctx.E, "%cp = ptr_add.i64 %tbl, %idx");
      Pir_Emit.Emit_Inst (Ctx.E, "%cb = load.i8 %cp, align 1");
      Pir_Emit.Emit_Inst (Ctx.E, "%c16 = zext.i16 %cb");
      Pir_Emit.Emit_Term (Ctx.E, "ret %c16");
      Pir_Emit.Emit_Label (Ctx.E, ".heap_m");
      Pir_Emit.Emit_Inst (Ctx.E, "%hp = inttoptr.ptr %data");
      Pir_Emit.Emit_Inst (Ctx.E, "%boff = shl.i64 %c64, 1");
      Pir_Emit.Emit_Inst (Ctx.E, "%ep = ptr_add.i64 %hp, %boff");
      Pir_Emit.Emit_Inst (Ctx.E, "%hv = load.i16 %ep, align 2");
      Pir_Emit.Emit_Term (Ctx.E, "ret %hv");
      Pir_Emit.Emit_Label (Ctx.E, ".ret_id");
      Pir_Emit.Emit_Term (Ctx.E, "ret %ch");
      Pir_Emit.End_Func (Ctx.E, Saved);
      return Fn_Sym;
   end Ensure_Wide_Map_Val_Helper;

   -- =========================================================================
   -- Shared String / Set / Mapping Helpers (Fixed, Bounded, Unbounded, Wide_*)
   -- =========================================================================

   function Emit_Set_Contains
     (Ctx     : in out Context;
      Set_Val : Expr_Val;
      Ch_Reg  : String;
      Is_Wide : Boolean) return String
   is
   begin
      if Is_Wide then
         declare
            Fn   : constant String := Ensure_Wide_Set_In_Helper (Ctx);
            Data : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsdt");
            R    : Unbounded_String;
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Data & " = load.i64 " & To_String (Set_Val.Reg) & ", align 8");
            Emit_Call_Or_Invoke (Ctx, Fn, Data & ", " & Ch_Reg, "i8", R, Nounwind => True);
            return To_String (R);
         end;
      else
         declare
            C64 : constant String := Emit_Widen_To_I64 (Ctx, Ch_Reg, "i8", True);
            EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "scep");
            B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "scb");
            R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "scr");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & To_String (Set_Val.Reg) & ", " & C64);
            Pir_Emit.Emit_Inst (Ctx.E, B  & " = load.i8 " & EP & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, R  & " = cmp_ne.i8 " & B & ", 0");
            return R;
         end;
      end if;
   end Emit_Set_Contains;

   function Emit_Str_Index_Set
     (Ctx         : in out Context;
      Src_Ptr     : String;
      Src_First64 : String;
      Src_Len64   : String;
      Set_Val     : Expr_Val;
      Test_I32    : String;
      Going_I32   : String;
      Is_Wide     : Boolean) return String
   is
      CTy    : constant String := (if Is_Wide then "i16" else "i8");
      CAl    : constant String := (if Is_Wide then "2" else "1");
      Is_Out : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxo");
      Is_Bk  : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxb");
      Zero64 : constant String := Emit_Int_Const (Ctx, 0, "i64", "isxz");
      Neg1   : constant String := Emit_Int_Const (Ctx, -1, "i64", "isxm1");
      Pos1   : constant String := Emit_Int_Const (Ctx, 1, "i64", "isxp1");
      LastI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxl");
      StartI : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxs");
      StepI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxd");
      Lp     : constant String := Pir_Emit.Next_Label (Ctx.E, "isx_lp");
      Bd     : constant String := Pir_Emit.Next_Label (Ctx.E, "isx_bd");
      Dn     : constant String := Pir_Emit.Next_Label (Ctx.E, "isx_dn");
      Idx    : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxi");
      CLo    : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxlo");
      CHi    : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxhi");
      Cnd    : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxc");
      Ch     : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxch");
      Mch    : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxm");
      Pos    : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxp");
      Nxt    : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxn");
      ResR   : constant String := Pir_Emit.Next_Reg (Ctx.E, "isxr");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, Is_Out & " = cmp_ne.i32 " & Test_I32 & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, LastI  & " = sub.i64 " & Src_Len64 & ", 1");
      Pir_Emit.Emit_Inst (Ctx.E, Is_Bk  & " = cmp_ne.i32 " & Going_I32 & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, StartI & " = select.i64 " & Is_Bk & ", " & LastI & ", " & Zero64);
      Pir_Emit.Emit_Inst (Ctx.E, StepI  & " = select.i64 " & Is_Bk & ", " & Neg1 & ", " & Pos1);
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & StartI & ")");
      Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, CLo & " = cmp_ge_s.i64 " & Idx & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, CHi & " = cmp_lt_s.i64 " & Idx & ", " & Src_Len64);
      Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = and.i8 " & CLo & ", " & CHi);
      Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(0)");
      Pir_Emit.Emit_Label (Ctx.E, Bd);
      declare
         CP  : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, Idx, Is_Wide);
         InS : Unbounded_String;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load." & CTy & " " & CP & ", align " & CAl);
         InS := To_Unbounded_String (Emit_Set_Contains (Ctx, Set_Val, Ch, Is_Wide));
         Pir_Emit.Emit_Inst (Ctx.E, Mch & " = xor.i8 " & To_String (InS) & ", " & Is_Out);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, Pos & " = add.i64 " & Src_First64 & ", " & Idx);
      Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", " & StepI);
      Pir_Emit.Emit_Term (Ctx.E, "br " & Mch & ", " & Dn & "(" & Pos & "), " & Lp & "(" & Nxt & ")");
      Pir_Emit.Emit_Label (Ctx.E, Dn, ResR & ": i64");
      return Emit_Int_Convert (Ctx, ResR, "i64", "i32", False);
   end Emit_Str_Index_Set;

   function Emit_Str_Count_Set
     (Ctx       : in out Context;
      Src_Ptr   : String;
      Src_Len64 : String;
      Set_Val   : Expr_Val;
      Is_Wide   : Boolean) return String
   is
      CTy  : constant String := (if Is_Wide then "i16" else "i8");
      CAl  : constant String := (if Is_Wide then "2" else "1");
      Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "csx_lp");
      Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "csx_bd");
      Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "csx_dn");
      Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxi");
      Cnt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxc");
      Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxk");
      Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxb");
      A64  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxa");
      NC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxn");
      Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxx");
      ResR : constant String := Pir_Emit.Next_Reg (Ctx.E, "csxr");
   begin
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0, 0)");
      Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64, " & Cnt & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Src_Len64);
      Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(" & Cnt & ")");
      Pir_Emit.Emit_Label (Ctx.E, Bd);
      declare
         CP  : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, Idx, Is_Wide);
         InS : Unbounded_String;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load." & CTy & " " & CP & ", align " & CAl);
         InS := To_Unbounded_String (Emit_Set_Contains (Ctx, Set_Val, Ch, Is_Wide));
         Pir_Emit.Emit_Inst (Ctx.E, A64 & " = zext.i64 " & To_String (InS));
      end;
      Pir_Emit.Emit_Inst (Ctx.E, NC  & " = add.i64 " & Cnt & ", " & A64);
      Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ", " & NC & ")");
      Pir_Emit.Emit_Label (Ctx.E, Dn, ResR & ": i64");
      return Emit_Int_Convert (Ctx, ResR, "i64", "i32", False);
   end Emit_Str_Count_Set;

   procedure Emit_Str_Find_Token
     (Ctx         : in out Context;
      Src_Ptr     : String;
      Src_First64 : String;
      Src_Len64   : String;
      Set_Val     : Expr_Val;
      Test_I32    : String;
      First_LV    : Expr_Val;
      Last_LV     : Expr_Val;
      Is_Wide     : Boolean)
   is
      CTy    : constant String := (if Is_Wide then "i16" else "i8");
      CAl    : constant String := (if Is_Wide then "2" else "1");
      Is_Out : constant String := Pir_Emit.Next_Reg (Ctx.E, "fto");
      Lp1    : constant String := Pir_Emit.Next_Label (Ctx.E, "ft_l1");
      Bd1    : constant String := Pir_Emit.Next_Label (Ctx.E, "ft_b1");
      NoneL  : constant String := Pir_Emit.Next_Label (Ctx.E, "ft_no");
      Lp2    : constant String := Pir_Emit.Next_Label (Ctx.E, "ft_l2");
      Bd2    : constant String := Pir_Emit.Next_Label (Ctx.E, "ft_b2");
      FndL   : constant String := Pir_Emit.Next_Label (Ctx.E, "ft_fn");
      DoneL  : constant String := Pir_Emit.Next_Label (Ctx.E, "ft_dn");
      I1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fti1");
      C1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftc1");
      Ch1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftb1");
      M1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftm1");
      N1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftn1");
      I2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fti2");
      C2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftc2");
      Ch2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftb2");
      M2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftm2");
      N2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftn2");
      EndI   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftei");
      FVal   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftfv");
      LM1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftlm");
      LVal   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftlv");
      FTy    : constant String := (if Length (First_LV.Pir_Type) > 0 then To_String (First_LV.Pir_Type) else "i32");
      LTy    : constant String := (if Length (Last_LV.Pir_Type) > 0 then To_String (Last_LV.Pir_Type) else "i32");
      FAl    : constant String := Pir_Emit.Img (Natural'Max (1, First_LV.Align));
      LAl    : constant String := Pir_Emit.Img (Natural'Max (1, Last_LV.Align));
   begin
      Pir_Emit.Emit_Inst (Ctx.E, Is_Out & " = cmp_ne.i32 " & Test_I32 & ", 0");
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp1 & "(0)");
      Pir_Emit.Emit_Label (Ctx.E, Lp1, I1 & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & I1 & ", " & Src_Len64);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C1 & ", " & Bd1 & ", " & NoneL);
      Pir_Emit.Emit_Label (Ctx.E, Bd1);
      declare
         CP1  : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, I1, Is_Wide);
         InS1 : Unbounded_String;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Ch1 & " = load." & CTy & " " & CP1 & ", align " & CAl);
         InS1 := To_Unbounded_String (Emit_Set_Contains (Ctx, Set_Val, Ch1, Is_Wide));
         Pir_Emit.Emit_Inst (Ctx.E, M1 & " = xor.i8 " & To_String (InS1) & ", " & Is_Out);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, N1 & " = add.i64 " & I1 & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "br " & M1 & ", " & Lp2 & "(" & N1 & "), " & Lp1 & "(" & N1 & ")");

      Pir_Emit.Emit_Label (Ctx.E, NoneL);
      declare
         FS : constant String := Emit_Int_Convert (Ctx, Src_First64, "i64", FTy, False);
         Z0 : constant String := Emit_Int_Const (Ctx, 0, LTy, "ftz");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, "store." & FTy & " " & FS & ", " & To_String (First_LV.Reg) & ", align " & FAl);
         Pir_Emit.Emit_Inst (Ctx.E, "store." & LTy & " " & Z0 & ", " & To_String (Last_LV.Reg) & ", align " & LAl);
      end;
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & DoneL);

      Pir_Emit.Emit_Label (Ctx.E, Lp2, I2 & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_lt_s.i64 " & I2 & ", " & Src_Len64);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C2 & ", " & Bd2 & ", " & FndL & "(" & I2 & ")");
      Pir_Emit.Emit_Label (Ctx.E, Bd2);
      declare
         CP2  : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, I2, Is_Wide);
         InS2 : Unbounded_String;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Ch2 & " = load." & CTy & " " & CP2 & ", align " & CAl);
         InS2 := To_Unbounded_String (Emit_Set_Contains (Ctx, Set_Val, Ch2, Is_Wide));
         Pir_Emit.Emit_Inst (Ctx.E, M2 & " = xor.i8 " & To_String (InS2) & ", " & Is_Out);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, N2 & " = add.i64 " & I2 & ", 1");
      Pir_Emit.Emit_Term (Ctx.E, "br " & M2 & ", " & Lp2 & "(" & N2 & "), " & FndL & "(" & I2 & ")");

      Pir_Emit.Emit_Label (Ctx.E, FndL, EndI & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, FVal & " = add.i64 " & Src_First64 & ", " & I1);
      Pir_Emit.Emit_Inst (Ctx.E, LM1  & " = sub.i64 " & EndI & ", 1");
      Pir_Emit.Emit_Inst (Ctx.E, LVal & " = add.i64 " & Src_First64 & ", " & LM1);
      declare
         FC : constant String := Emit_Int_Convert (Ctx, FVal, "i64", FTy, False);
         LC : constant String := Emit_Int_Convert (Ctx, LVal, "i64", LTy, False);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, "store." & FTy & " " & FC & ", " & To_String (First_LV.Reg) & ", align " & FAl);
         Pir_Emit.Emit_Inst (Ctx.E, "store." & LTy & " " & LC & ", " & To_String (Last_LV.Reg) & ", align " & LAl);
      end;
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & DoneL);

      Pir_Emit.Emit_Label (Ctx.E, DoneL);
   end Emit_Str_Find_Token;

   procedure Emit_Str_Trim_Set
     (Ctx       : in out Context;
      SP        : String;
      SL64      : String;
      Left_Set  : Expr_Val;
      Right_Set : Expr_Val;
      Out_Ptr   : out Unbounded_String;
      Out_L64   : out Unbounded_String;
      Is_Wide   : Boolean)
   is
      CTy  : constant String := (if Is_Wide then "i16" else "i8");
      CAl  : constant String := (if Is_Wide then "2" else "1");
      L_Lp : constant String := Pir_Emit.Next_Label (Ctx.E, "tsl_lp");
      L_Ch : constant String := Pir_Emit.Next_Label (Ctx.E, "tsl_ch");
      L_Dn : constant String := Pir_Emit.Next_Label (Ctx.E, "tsl_dn");
      R_Lp : constant String := Pir_Emit.Next_Label (Ctx.E, "tsr_lp");
      R_Ch : constant String := Pir_Emit.Next_Label (Ctx.E, "tsr_ch");
      R_Dn : constant String := Pir_Emit.Next_Label (Ctx.E, "tsr_dn");
      I_L  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsil");
      I_L2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsil2");
      I_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsir");
      I_R2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsir2");
      C1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsc1");
      B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsb1");
      NL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsnl");
      C3   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsc3");
      RM1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsrm");
      B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsb2");
      OutL : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsol");
   begin
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Lp & "(0)");
      Pir_Emit.Emit_Label (Ctx.E, L_Lp, I_L & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & I_L & ", " & SL64);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C1 & ", " & L_Ch & ", " & L_Dn & "(" & I_L & ")");
      Pir_Emit.Emit_Label (Ctx.E, L_Ch);
      declare
         P1  : constant String := Emit_Char_Ptr (Ctx, SP, I_L, Is_Wide);
         In1 : Unbounded_String;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load." & CTy & " " & P1 & ", align " & CAl);
         In1 := To_Unbounded_String (Emit_Set_Contains (Ctx, Left_Set, B1, Is_Wide));
         Pir_Emit.Emit_Inst (Ctx.E, NL & " = add.i64 " & I_L & ", 1");
         Pir_Emit.Emit_Term (Ctx.E, "br " & To_String (In1) & ", " & L_Lp & "(" & NL & "), " & L_Dn & "(" & I_L & ")");
      end;
      Pir_Emit.Emit_Label (Ctx.E, L_Dn, I_L2 & ": i64");
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & R_Lp & "(" & SL64 & ")");
      Pir_Emit.Emit_Label (Ctx.E, R_Lp, I_R & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, C3 & " = cmp_gt_s.i64 " & I_R & ", " & I_L2);
      Pir_Emit.Emit_Term (Ctx.E, "br " & C3 & ", " & R_Ch & ", " & R_Dn & "(" & I_R & ")");
      Pir_Emit.Emit_Label (Ctx.E, R_Ch);
      Pir_Emit.Emit_Inst (Ctx.E, RM1 & " = sub.i64 " & I_R & ", 1");
      declare
         P2  : constant String := Emit_Char_Ptr (Ctx, SP, RM1, Is_Wide);
         In2 : Unbounded_String;
      begin
         Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load." & CTy & " " & P2 & ", align " & CAl);
         In2 := To_Unbounded_String (Emit_Set_Contains (Ctx, Right_Set, B2, Is_Wide));
         Pir_Emit.Emit_Term (Ctx.E, "br " & To_String (In2) & ", " & R_Lp & "(" & RM1 & "), " & R_Dn & "(" & I_R & ")");
      end;
      Pir_Emit.Emit_Label (Ctx.E, R_Dn, I_R2 & ": i64");
      Out_Ptr := To_Unbounded_String (Emit_Char_Ptr (Ctx, SP, I_L2, Is_Wide));
      Pir_Emit.Emit_Inst (Ctx.E, OutL & " = sub.i64 " & I_R2 & ", " & I_L2);
      Out_L64 := To_Unbounded_String (OutL);
   end Emit_Str_Trim_Set;

   function Emit_Str_Index_Non_Blank
     (Ctx         : in out Context;
      Src_Ptr     : String;
      Src_First64 : String;
      Src_Len64   : String;
      Going_I32   : String;
      Is_Wide     : Boolean) return String
   is
      CTy    : constant String := (if Is_Wide then "i16" else "i8");
      CAl    : constant String := (if Is_Wide then "2" else "1");
      Is_Bk  : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbbk");
      Zero64 : constant String := Emit_Int_Const (Ctx, 0, "i64", "nbz");
      Neg1   : constant String := Emit_Int_Const (Ctx, -1, "i64", "nbm1");
      Pos1   : constant String := Emit_Int_Const (Ctx, 1, "i64", "nbp1");
      LastI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbl");
      StartI : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbst");
      StepI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbdp");
      Lp     : constant String := Pir_Emit.Next_Label (Ctx.E, "nb_lp");
      Bd     : constant String := Pir_Emit.Next_Label (Ctx.E, "nb_bd");
      Dn     : constant String := Pir_Emit.Next_Label (Ctx.E, "nb_dn");
      Idx    : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbi");
      CLo    : constant String := Pir_Emit.Next_Reg (Ctx.E, "nblo");
      CHi    : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbhi");
      Cnd    : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbc");
      Ch     : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbch");
      NotSp  : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbns");
      Pos    : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbps");
      Nxt    : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbnx");
      ResR   : constant String := Pir_Emit.Next_Reg (Ctx.E, "nbr");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, LastI  & " = sub.i64 " & Src_Len64 & ", 1");
      Pir_Emit.Emit_Inst (Ctx.E, Is_Bk  & " = cmp_ne.i32 " & Going_I32 & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, StartI & " = select.i64 " & Is_Bk & ", " & LastI & ", " & Zero64);
      Pir_Emit.Emit_Inst (Ctx.E, StepI  & " = select.i64 " & Is_Bk & ", " & Neg1 & ", " & Pos1);
      Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & StartI & ")");
      Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
      Pir_Emit.Emit_Inst (Ctx.E, CLo & " = cmp_ge_s.i64 " & Idx & ", 0");
      Pir_Emit.Emit_Inst (Ctx.E, CHi & " = cmp_lt_s.i64 " & Idx & ", " & Src_Len64);
      Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = and.i8 " & CLo & ", " & CHi);
      Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(0)");
      Pir_Emit.Emit_Label (Ctx.E, Bd);
      declare
         CP : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, Idx, Is_Wide);
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load." & CTy & " " & CP & ", align " & CAl);
      end;
      Pir_Emit.Emit_Inst (Ctx.E, NotSp & " = cmp_ne." & CTy & " " & Ch & ", 32");
      Pir_Emit.Emit_Inst (Ctx.E, Pos   & " = add.i64 " & Src_First64 & ", " & Idx);
      Pir_Emit.Emit_Inst (Ctx.E, Nxt   & " = add.i64 " & Idx & ", " & StepI);
      Pir_Emit.Emit_Term (Ctx.E, "br " & NotSp & ", " & Dn & "(" & Pos & "), " & Lp & "(" & Nxt & ")");
      Pir_Emit.Emit_Label (Ctx.E, Dn, ResR & ": i64");
      return Emit_Int_Convert (Ctx, ResR, "i64", "i32", False);
   end Emit_Str_Index_Non_Blank;

   procedure Emit_Str_Translate_Buf
     (Ctx       : in out Context;
      Src_Ptr   : String;
      Src_Len64 : String;
      Map_Val   : Expr_Val;
      Out_Buf   : String;
      Is_Wide   : Boolean)
   is
      CTy : constant String := (if Is_Wide then "i16" else "i8");
      CAl : constant String := (if Is_Wide then "2" else "1");
      MTI : constant Type_Info := Get_Type_Info (Ctx, Map_Val.Ada_Type);
   begin
      if MTI.Kind = TK_Fat_Subp then
         declare
            Sig_Sym : constant String := (if Is_Wide then "@__ada_sig_wmapfn" else "@__ada_sig_cmapfn");
            P0      : constant String := Pir_Emit.Next_Reg (Ctx.E, "mfp0");
            P1      : constant String := Pir_Emit.Next_Reg (Ctx.E, "mfp1");
            Fn_Ptr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mffn");
            SL_Ptr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mfsl");
            TLp     : constant String := Pir_Emit.Next_Label (Ctx.E, "tmf_lp");
            TBd     : constant String := Pir_Emit.Next_Label (Ctx.E, "tmf_bd");
            TDn     : constant String := Pir_Emit.Next_Label (Ctx.E, "tmf_dn");
            Idx     : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfi");
            Cnd     : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfc");
            Ch      : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfch");
            OutC    : Unbounded_String;
            Nxt     : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfn");
         begin
            Pir_Emit.Add_Sig_Decl (Ctx.E, Sig_Sym, "sig " & Sig_Sym & " = (ptr, " & CTy & ") -> " & CTy & " cc ""c""");
            Pir_Emit.Emit_Inst (Ctx.E, P0     & " = field_ptr @AdaFatSubp, " & To_String (Map_Val.Reg) & ", 0");
            Pir_Emit.Emit_Inst (Ctx.E, P1     & " = field_ptr @AdaFatSubp, " & To_String (Map_Val.Reg) & ", 1");
            Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & P0 & ", align 8");
            Emit_Null_Check (Ctx, Fn_Ptr);
            Pir_Emit.Emit_Inst (Ctx.E, SL_Ptr & " = load.ptr " & P1 & ", align 8");
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & TLp & "(0)");
            Pir_Emit.Emit_Label (Ctx.E, TLp, Idx & ": i64");
            Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Src_Len64);
            Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & TBd & ", " & TDn);
            Pir_Emit.Emit_Label (Ctx.E, TBd);
            declare
               SP   : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, Idx, Is_Wide);
               DstP : constant String := Emit_Char_Ptr (Ctx, Out_Buf, Idx, Is_Wide);
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load." & CTy & " " & SP & ", align " & CAl);
               Emit_Indirect_Call_Or_Invoke (Ctx, Sig_Sym, Fn_Ptr, SL_Ptr & ", " & Ch, CTy, OutC);
               Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & To_String (OutC) & ", " & DstP & ", align " & CAl);
            end;
            Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & TLp & "(" & Nxt & ")");
            Pir_Emit.Emit_Label (Ctx.E, TDn);
         end;
      elsif Is_Wide then
         declare
            Fn   : constant String := Ensure_Wide_Map_Val_Helper (Ctx);
            Data : constant String := Pir_Emit.Next_Reg (Ctx.E, "wmdt");
            TLp  : constant String := Pir_Emit.Next_Label (Ctx.E, "twm_lp");
            TBd  : constant String := Pir_Emit.Next_Label (Ctx.E, "twm_bd");
            TDn  : constant String := Pir_Emit.Next_Label (Ctx.E, "twm_dn");
            Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "twmi");
            Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "twmc");
            Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "twmch");
            OutC : Unbounded_String;
            Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "twmn");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Data & " = load.i64 " & To_String (Map_Val.Reg) & ", align 8");
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & TLp & "(0)");
            Pir_Emit.Emit_Label (Ctx.E, TLp, Idx & ": i64");
            Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Src_Len64);
            Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & TBd & ", " & TDn);
            Pir_Emit.Emit_Label (Ctx.E, TBd);
            declare
               SP   : constant String := Emit_Char_Ptr (Ctx, Src_Ptr, Idx, True);
               DstP : constant String := Emit_Char_Ptr (Ctx, Out_Buf, Idx, True);
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load.i16 " & SP & ", align 2");
               Emit_Call_Or_Invoke (Ctx, Fn, Data & ", " & Ch, "i16", OutC, Nounwind => True);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & To_String (OutC) & ", " & DstP & ", align 2");
            end;
            Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & TLp & "(" & Nxt & ")");
            Pir_Emit.Emit_Label (Ctx.E, TDn);
         end;
      else
         declare
            ZL   : constant String := Pir_Emit.Next_Label (Ctx.E, "tcz_l");
            ZB   : constant String := Pir_Emit.Next_Label (Ctx.E, "tcz_b");
            ZD   : constant String := Pir_Emit.Next_Label (Ctx.E, "tcz_d");
            ZI   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tczi");
            ZC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tczc");
            ZP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tczp");
            ZV   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tczv");
            ZN   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tczn");
            ZX   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tczx");
            IsId : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcid");
            TLp  : constant String := Pir_Emit.Next_Label (Ctx.E, "tc_lp");
            TBd  : constant String := Pir_Emit.Next_Label (Ctx.E, "tc_bd");
            TDn  : constant String := Pir_Emit.Next_Label (Ctx.E, "tc_dn");
            Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tci");
            Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcc");
            SP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcsp");
            Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcch");
            C64  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcc6");
            MP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcmp");
            MVB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcmv");
            OutB : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcob");
            DstP : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcdp");
            Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcnx");
         begin
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & ZL & "(0)");
            Pir_Emit.Emit_Label (Ctx.E, ZL, ZI & ": i64");
            Pir_Emit.Emit_Inst (Ctx.E, ZC & " = cmp_lt_s.i64 " & ZI & ", 256");
            Pir_Emit.Emit_Term (Ctx.E, "br " & ZC & ", " & ZB & ", " & ZD & "(1)");
            Pir_Emit.Emit_Label (Ctx.E, ZB);
            Pir_Emit.Emit_Inst (Ctx.E, ZP & " = ptr_add.i64 " & To_String (Map_Val.Reg) & ", " & ZI);
            Pir_Emit.Emit_Inst (Ctx.E, ZV & " = load.i8 " & ZP & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, ZN & " = cmp_ne.i8 " & ZV & ", 0");
            Pir_Emit.Emit_Inst (Ctx.E, ZX & " = add.i64 " & ZI & ", 1");
            Pir_Emit.Emit_Term (Ctx.E, "br " & ZN & ", " & ZD & "(0), " & ZL & "(" & ZX & ")");
            Pir_Emit.Emit_Label (Ctx.E, ZD, IsId & ": i8");
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & TLp & "(0)");
            Pir_Emit.Emit_Label (Ctx.E, TLp, Idx & ": i64");
            Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Src_Len64);
            Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & TBd & ", " & TDn);
            Pir_Emit.Emit_Label (Ctx.E, TBd);
            Pir_Emit.Emit_Inst (Ctx.E, SP   & " = ptr_add.i64 " & Src_Ptr & ", " & Idx);
            Pir_Emit.Emit_Inst (Ctx.E, Ch   & " = load.i8 " & SP & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, C64  & " = zext.i64 " & Ch);
            Pir_Emit.Emit_Inst (Ctx.E, MP   & " = ptr_add.i64 " & To_String (Map_Val.Reg) & ", " & C64);
            Pir_Emit.Emit_Inst (Ctx.E, MVB  & " = load.i8 " & MP & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, OutB & " = select.i8 " & IsId & ", " & Ch & ", " & MVB);
            Pir_Emit.Emit_Inst (Ctx.E, DstP & " = ptr_add.i64 " & Out_Buf & ", " & Idx);
            Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & OutB & ", " & DstP & ", align 1");
            Pir_Emit.Emit_Inst (Ctx.E, Nxt  & " = add.i64 " & Idx & ", 1");
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & TLp & "(" & Nxt & ")");
            Pir_Emit.Emit_Label (Ctx.E, TDn);
         end;
      end if;
   end Emit_Str_Translate_Buf;

   function Emit_Char_Map_Expr
     (Ctx     : in out Context;
      Map_E   : Node_Id;
      Is_Wide : Boolean) return Expr_Val
   is
   begin
      if not Is_Wide and then Node_Valid (Map_E) then
         declare
            MR  : constant Node_Rec := Get_Node (Map_E);
            Sel : constant Node_Id :=
              (if MR.Elem_Kind = An_Expression and then MR.Expr_Kind = A_Selected_Component and then Node_Valid (MR.C2)
               then MR.C2 else Map_E);
            SR  : constant Node_Rec := Get_Node (Sel);
            Ref : constant Node_Id :=
              (if Node_Valid (SR.Sem_Decl) then SR.Sem_Decl
               elsif Node_Valid (SR.Sem_Def) then SR.Sem_Def
               elsif Node_Valid (MR.Sem_Decl) then MR.Sem_Decl
               else MR.Sem_Def);
         begin
            if Node_Valid (Ref) and then Unit_Valid (Get_Node (Ref).Unit) then
               declare
                  UName : constant String := To_Lower (To_String (Get_Unit (Get_Node (Ref).Unit).Full_Name));
                  Nm    : constant String :=
                    (if SR.Name /= Nil_Name_Id then To_Lower (Name_Text (SR.Name)) else "");
                  Row   : Integer := -1;
               begin
                  if UName = "ada.strings.maps.constants" then
                     if Nm = "lower_case_map" then
                        Row := 0;
                     elsif Nm = "upper_case_map" then
                        Row := 1;
                     elsif Nm = "basic_map" then
                        Row := 2;
                     end if;
                  end if;
                  if Row >= 0 then
                     declare
                        Ign  : constant String := Ensure_Wide_Map_Val_Helper (Ctx);
                        pragma Unreferenced (Ign);
                        Base : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmtb");
                        Ptr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmtp");
                        OutV : Expr_Val;
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Base & " = addr @__ada_wconst_maps");
                        Pir_Emit.Emit_Inst (Ctx.E, Ptr & " = ptr_add.i64 " & Base & ", " & Pir_Emit.Img (Row * 256));
                        OutV.Kind     := EK_Addr;
                        OutV.Reg      := To_Unbounded_String (Ptr);
                        OutV.Ada_Type := MR.Sem_Type;
                        OutV.Pir_Type := To_Unbounded_String ("ptr");
                        OutV.Align    := 1;
                        return OutV;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
      return Emit_Expr (Ctx, Map_E);
   end Emit_Char_Map_Expr;

   function Emit_Apply_Str_Mapping
     (Ctx       : in out Context;
      Formals   : Formal_Vecs.Vector;
      Src_Ptr   : String;
      Src_Len64 : String;
      Pat_Len64 : String;
      Is_Wide   : Boolean) return String
   is
      CAl : constant String := (if Is_Wide then "2" else "1");
   begin
      for K in 1 .. Natural (Formals.Length) loop
         declare
            FP : constant Formal_Param := Formals.Element (K);
         begin
            if Node_Valid (FP.Def_Name)
              and then To_Lower (Name_Text (Get_Node (FP.Def_Name).Name)) = "mapping"
            then
               declare
                  MTI : constant Type_Info := Get_Type_Info (Ctx, FP.Param_Type);
               begin
                  if Node_Valid (FP.Actual_E) or else MTI.Kind = TK_Fat_Subp then
                     declare
                        EmptyP : constant String := Pir_Emit.Next_Reg (Ctx.E, "mpep");
                        MV     : constant Expr_Val := Emit_Char_Map_Expr (Ctx, Effective_Actual (FP), Is_Wide);
                        ASz    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mpas");
                        Buf    : Unbounded_String;
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, EmptyP & " = cmp_le_s.i64 " & Pat_Len64 & ", 0");
                        Emit_Check_Fail_If (Ctx, EmptyP, "@__ada_exc_pattern_error");
                        Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & Src_Len64 & ", 1");
                        declare
                           AB : constant String := Emit_Byte_Len (Ctx, ASz, Is_Wide);
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AB & ", " & CAl, "ptr", Buf, Nounwind => True);
                        end;
                        Emit_Str_Translate_Buf (Ctx, Src_Ptr, Src_Len64, MV, To_String (Buf), Is_Wide);
                        return To_String (Buf);
                     end;
                  end if;
               end;
            end if;
         end;
      end loop;
      return Src_Ptr;
   end Emit_Apply_Str_Mapping;

   procedure Emit_Fixed_Move_Core
     (Ctx     : in out Context;
      Src_P   : String;
      Src_L64 : String;
      Dst_P   : String;
      Dst_L64 : String;
      Drop32  : String;
      Just32  : String;
      Pad     : String;
      Is_Wide : Boolean)
   is
      CTy    : constant String := (if Is_Wide then "i16" else "i8");
      CAl    : constant String := (if Is_Wide then "2" else "1");
      ASz    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvas");
      SafeP  : Unbounded_String;
      Longer : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvgt");
      L_Long : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_lg");
      L_Fit  : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_ft");
      L_Done : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_dn");
   begin
      -- Copy Source to scratch buffer first so aliasing (e.g. Trim/Move onto self) is always safe
      Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & Src_L64 & ", 1");
      declare
         AB  : constant String := Emit_Byte_Len (Ctx, ASz, Is_Wide);
         SLB : constant String := Emit_Byte_Len (Ctx, Src_L64, Is_Wide);
      begin
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AB & ", " & CAl, "ptr", SafeP, Nounwind => True);
         Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (SafeP) & ", " & Src_P & ", " & SLB & ", align " & CAl);
      end;

      Pir_Emit.Emit_Inst (Ctx.E, Longer & " = cmp_gt_s.i64 " & Src_L64 & ", " & Dst_L64);
      Pir_Emit.Emit_Term (Ctx.E, "br " & Longer & ", " & L_Long & ", " & L_Fit);

      -- Case 1: Src_L64 > Dst_L64 (truncation required according to Drop)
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
         CB     : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvcb");
         NotP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvnp");
         CN     : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvcn");
         UseR   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvur");
         UseR2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvur2");
         SOff   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvso");
         IsJC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvjc");
         BadC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvbc");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Diff  & " = sub.i64 " & Src_L64 & ", " & Dst_L64);
         Pir_Emit.Emit_Inst (Ctx.E, IsErr & " = cmp_eq.i32 " & Drop32 & ", 2");
         Pir_Emit.Emit_Inst (Ctx.E, IsDL  & " = cmp_eq.i32 " & Drop32 & ", 0");
         Pir_Emit.Emit_Inst (Ctx.E, IsJL  & " = cmp_eq.i32 " & Just32 & ", 0");
         Pir_Emit.Emit_Inst (Ctx.E, IsJR  & " = cmp_eq.i32 " & Just32 & ", 1");
         Pir_Emit.Emit_Inst (Ctx.E, IsJC  & " = cmp_eq.i32 " & Just32 & ", 2");
         Pir_Emit.Emit_Term (Ctx.E, "br " & IsErr & ", " & L_ChkE & ", " & L_CpL);
         Pir_Emit.Emit_Label (Ctx.E, L_ChkE);
         Pir_Emit.Emit_Inst (Ctx.E, BadC & " = and.i8 " & IsErr & ", " & IsJC);
         Emit_Check_Fail_If (Ctx, BadC, "@__ada_exc_length_error");
         Pir_Emit.Emit_Inst (Ctx.E, ChkSt & " = select.i64 " & IsJL & ", " & Dst_L64 & ", " & Zero64);
         Pir_Emit.Emit_Inst (Ctx.E, ChkEn & " = select.i64 " & IsJL & ", " & Src_L64 & ", " & Diff);
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_CLp & "(" & ChkSt & ")");
         Pir_Emit.Emit_Label (Ctx.E, L_CLp, CI & ": i64");
         Pir_Emit.Emit_Inst (Ctx.E, CC & " = cmp_lt_s.i64 " & CI & ", " & ChkEn);
         Pir_Emit.Emit_Term (Ctx.E, "br " & CC & ", " & L_CBd & ", " & L_CpL);
         Pir_Emit.Emit_Label (Ctx.E, L_CBd);
         declare
            CP : constant String := Emit_Char_Ptr (Ctx, To_String (SafeP), CI, Is_Wide);
         begin
            Pir_Emit.Emit_Inst (Ctx.E, CB & " = load." & CTy & " " & CP & ", align " & CAl);
         end;
         Pir_Emit.Emit_Inst (Ctx.E, NotP & " = cmp_ne." & CTy & " " & CB & ", " & Pad);
         Emit_Check_Fail_If (Ctx, NotP, "@__ada_exc_length_error");
         Pir_Emit.Emit_Inst (Ctx.E, CN & " = add.i64 " & CI & ", 1");
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_CLp & "(" & CN & ")");

         Pir_Emit.Emit_Label (Ctx.E, L_CpL);
         Pir_Emit.Emit_Inst (Ctx.E, UseR  & " = and.i8 " & IsErr & ", " & IsJR);
         Pir_Emit.Emit_Inst (Ctx.E, UseR2 & " = or.i8 " & IsDL & ", " & UseR);
         Pir_Emit.Emit_Inst (Ctx.E, SOff  & " = select.i64 " & UseR2 & ", " & Diff & ", " & Zero64);
         declare
            SP2 : constant String := Emit_Char_Ptr (Ctx, To_String (SafeP), SOff, Is_Wide);
            TB  : constant String := Emit_Byte_Len (Ctx, Dst_L64, Is_Wide);
         begin
            Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst_P & ", " & SP2 & ", " & TB & ", align " & CAl);
         end;
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
      end;

      -- Case 2: Src_L64 <= Dst_L64 (pad and justify)
      Pir_Emit.Emit_Label (Ctx.E, L_Fit);
      declare
         PadL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvpl");
         Half   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvhf");
         Zero64 : constant String := Emit_Int_Const (Ctx, 0, "i64", "mvz2");
         IsJR   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvfr");
         IsJC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvfc");
         Off1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvo1");
         DOff   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvdo");
      begin
         Emit_Char_Fill (Ctx, Dst_P, Pad, Dst_L64, Is_Wide);
         Pir_Emit.Emit_Inst (Ctx.E, PadL & " = sub.i64 " & Dst_L64 & ", " & Src_L64);
         Pir_Emit.Emit_Inst (Ctx.E, Half & " = shr.i64 " & PadL & ", 1");
         Pir_Emit.Emit_Inst (Ctx.E, IsJR & " = cmp_eq.i32 " & Just32 & ", 1");
         Pir_Emit.Emit_Inst (Ctx.E, IsJC & " = cmp_eq.i32 " & Just32 & ", 2");
         Pir_Emit.Emit_Inst (Ctx.E, Off1 & " = select.i64 " & IsJR & ", " & PadL & ", " & Zero64);
         Pir_Emit.Emit_Inst (Ctx.E, DOff & " = select.i64 " & IsJC & ", " & Half & ", " & Off1);
         declare
            DP2 : constant String := Emit_Char_Ptr (Ctx, Dst_P, DOff, Is_Wide);
            SB  : constant String := Emit_Byte_Len (Ctx, Src_L64, Is_Wide);
         begin
            Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & To_String (SafeP) & ", " & SB & ", align " & CAl);
         end;
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
      end;

      Pir_Emit.Emit_Label (Ctx.E, L_Done);
   end Emit_Fixed_Move_Core;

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
   -- Ada.Characters.Handling Scalar Operations (shared by direct calls & P'Access thunks)
   -- =========================================================================

   function Emit_Char_Handling_Scalar_Op
     (Ctx      : in out Context;
      Subp_Low : String;
      Ch       : String;
      Ch_Pir   : String;
      SubC     : String;
      Handled  : out Boolean) return String
   is
      function Emit_In_Range_U8 (C : String; Lo, Hi : Integer_64) return String is
         C1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cl");
         C2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ch");
         R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cr");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_ge_u.i8 " & C & ", " & Pir_Emit.Img (Long_Long_Integer (Lo)));
         Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_le_u.i8 " & C & ", " & Pir_Emit.Img (Long_Long_Integer (Hi)));
         Pir_Emit.Emit_Inst (Ctx.E, R  & " = and.i8 " & C1 & ", " & C2);
         return R;
      end Emit_In_Range_U8;

      function Emit_Or2 (A, B : String) return String is
         R : constant String := Pir_Emit.Next_Reg (Ctx.E, "cor");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, R & " = or.i8 " & A & ", " & B);
         return R;
      end Emit_Or2;

      function Emit_Is_Upper_U8 (C : String) return String is
      begin
         return Emit_Or2
           (Emit_Or2 (Emit_In_Range_U8 (C, 65, 90), Emit_In_Range_U8 (C, 192, 214)),
            Emit_In_Range_U8 (C, 216, 222));
      end Emit_Is_Upper_U8;

      function Emit_Is_Lower_U8 (C : String) return String is
      begin
         return Emit_Or2
           (Emit_Or2 (Emit_In_Range_U8 (C, 97, 122), Emit_In_Range_U8 (C, 223, 246)),
            Emit_In_Range_U8 (C, 248, 255));
      end Emit_Is_Lower_U8;

      function Emit_Is_Letter_U8 (C : String) return String is
      begin
         return Emit_Or2 (Emit_Is_Upper_U8 (C), Emit_Is_Lower_U8 (C));
      end Emit_Is_Letter_U8;

      function Emit_Is_Graphic_U8 (C : String) return String is
      begin
         return Emit_Or2 (Emit_In_Range_U8 (C, 32, 126), Emit_In_Range_U8 (C, 160, 255));
      end Emit_Is_Graphic_U8;

      function Emit_Is_Basic_U8 (C : String) return String is
         C198 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb1");
         C208 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb2");
         C222 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb3");
         C223 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb4");
         C230 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb5");
         C240 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb6");
         C254 : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb7");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, C198 & " = cmp_eq.i8 " & C & ", 198");
         Pir_Emit.Emit_Inst (Ctx.E, C208 & " = cmp_eq.i8 " & C & ", 208");
         Pir_Emit.Emit_Inst (Ctx.E, C222 & " = cmp_eq.i8 " & C & ", 222");
         Pir_Emit.Emit_Inst (Ctx.E, C223 & " = cmp_eq.i8 " & C & ", 223");
         Pir_Emit.Emit_Inst (Ctx.E, C230 & " = cmp_eq.i8 " & C & ", 230");
         Pir_Emit.Emit_Inst (Ctx.E, C240 & " = cmp_eq.i8 " & C & ", 240");
         Pir_Emit.Emit_Inst (Ctx.E, C254 & " = cmp_eq.i8 " & C & ", 254");
         return Emit_Or2
           (Emit_Or2 (Emit_In_Range_U8 (C, 65, 90), Emit_In_Range_U8 (C, 97, 122)),
            Emit_Or2
              (Emit_Or2 (Emit_Or2 (C198, C208), Emit_Or2 (C222, C223)),
               Emit_Or2 (Emit_Or2 (C230, C240), C254)));
      end Emit_Is_Basic_U8;

      function Emit_Case_Char (C : String; To_Up : Boolean) return String is
         Cond : constant String :=
           (if To_Up then
              Emit_Or2
                (Emit_Or2 (Emit_In_Range_U8 (C, 97, 122), Emit_In_Range_U8 (C, 224, 246)),
                 Emit_In_Range_U8 (C, 248, 254))
            else
              Emit_Is_Upper_U8 (C));
         Sh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cs");
         Sel  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cc");
      begin
         if To_Up then
            Pir_Emit.Emit_Inst (Ctx.E, Sh & " = sub.i8 " & C & ", 32");
         else
            Pir_Emit.Emit_Inst (Ctx.E, Sh & " = add.i8 " & C & ", 32");
         end if;
         Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Cond & ", " & Sh & ", " & C);
         return Sel;
      end Emit_Case_Char;

      function Emit_To_Basic_Char (C : String) return String is
         Tbl  : constant String := Ensure_Latin1_To_Basic_Table (Ctx);
         TA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bta");
         C64  : constant String := Emit_Widen_To_I64 (Ctx, C, "i8", True);
         EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bep");
         OutC : constant String := Pir_Emit.Next_Reg (Ctx.E, "boc");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, TA   & " = addr " & Tbl);
         Pir_Emit.Emit_Inst (Ctx.E, EP   & " = ptr_add.i64 " & TA & ", " & C64);
         Pir_Emit.Emit_Inst (Ctx.E, OutC & " = load.i8 " & EP & ", align 1");
         return OutC;
      end Emit_To_Basic_Char;
   begin
      Handled := True;
      if Subp_Low = "to_lower" or else Subp_Low = "to_upper" then
         return Emit_Case_Char (Ch, Subp_Low = "to_upper");
      elsif Subp_Low = "to_basic" then
         return Emit_To_Basic_Char (Ch);
      elsif Subp_Low = "is_lower" then
         return Emit_Is_Lower_U8 (Ch);
      elsif Subp_Low = "is_upper" then
         return Emit_Is_Upper_U8 (Ch);
      elsif Subp_Low = "is_basic" then
         return Emit_Is_Basic_U8 (Ch);
      elsif Subp_Low = "is_digit" then
         return Emit_In_Range_U8 (Ch, 48, 57);
      elsif Subp_Low = "is_letter" then
         return Emit_Is_Letter_U8 (Ch);
      elsif Subp_Low = "is_alphanumeric" then
         return Emit_Or2 (Emit_Is_Letter_U8 (Ch), Emit_In_Range_U8 (Ch, 48, 57));
      elsif Subp_Low = "is_hexadecimal_digit" then
         return Emit_Or2
           (Emit_In_Range_U8 (Ch, 48, 57),
            Emit_Or2 (Emit_In_Range_U8 (Ch, 65, 70), Emit_In_Range_U8 (Ch, 97, 102)));
      elsif Subp_Low = "is_control" then
         return Emit_Or2 (Emit_In_Range_U8 (Ch, 0, 31), Emit_In_Range_U8 (Ch, 127, 159));
      elsif Subp_Low = "is_graphic" then
         return Emit_Is_Graphic_U8 (Ch);
      elsif Subp_Low = "is_special" then
         declare
            G1 : constant String := Emit_Is_Graphic_U8 (Ch);
            AN : constant String := Emit_Or2 (Emit_Is_Letter_U8 (Ch), Emit_In_Range_U8 (Ch, 48, 57));
            N1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "s3");
            R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "s4");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, N1 & " = xor.i8 " & AN & ", 1");
            Pir_Emit.Emit_Inst (Ctx.E, R  & " = and.i8 " & G1 & ", " & N1);
            return R;
         end;
      elsif Subp_Low = "is_iso_646" then
         declare
            R : constant String := Pir_Emit.Next_Reg (Ctx.E, "i646");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = cmp_le_u.i8 " & Ch & ", 127");
            return R;
         end;
      elsif Subp_Low = "to_iso_646" then
         declare
            Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "t6ok");
            Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "t6r");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i8 " & Ch & ", 127");
            Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Ok & ", " & Ch & ", " & SubC);
            return Sel;
         end;
      elsif Subp_Low = "is_character" then
         declare
            W16 : constant String := Emit_Int_Convert (Ctx, Ch, Ch_Pir, "i16", True);
            R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ich");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = cmp_le_u.i16 " & W16 & ", 255");
            return R;
         end;
      elsif Subp_Low = "to_character" then
         declare
            W16 : constant String := Emit_Int_Convert (Ctx, Ch, Ch_Pir, "i16", True);
            Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcok");
            C8  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tc8");
            Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "tcr");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = cmp_le_u.i16 " & W16 & ", 255");
            Pir_Emit.Emit_Inst (Ctx.E, C8  & " = trunc.i8 " & W16);
            Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & Ok & ", " & C8 & ", " & SubC);
            return Sel;
         end;
      elsif Subp_Low = "to_wide_character" then
         return Emit_Int_Convert (Ctx, Ch, Ch_Pir, "i16", True);
      else
         Handled := False;
         return "";
      end if;
   end Emit_Char_Handling_Scalar_Op;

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
                  SrcP : Unbounded_String;
               begin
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

                  if DTI.Kind = TK_Constrained_Array and then DTI.Is_Dynamic then
                     -- Dynamically-bounded constrained array target (e.g. packed bit array in LENGTH_CHECK):
                     -- compute target bounds & byte size and return EK_Slice with populated bounds!
                     declare
                        ND       : constant Positive := Positive'Max (1, DTI.NDims);
                        Dummy_R  : Expr_Val;
                        F_Regs   : Str_Array;
                        L_Regs   : Str_Array;
                        Tot_E    : Unbounded_String;
                        Tot_B    : Unbounded_String;
                        Dst_B    : Unbounded_String;
                        Alloc_Sz : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucasz");
                        Dst_Ptr  : Unbounded_String;
                        CP_B     : constant String := Pir_Emit.Next_Reg (Ctx.E, "uccpb");
                        SSz_C    : constant String := Emit_Int_Const (Ctx, Integer_64 (SSz), "i64", "ucssz");
                        Has_Cp   : constant String := Pir_Emit.Next_Reg (Ctx.E, "uchc");
                        Do_Cp    : constant String := Pir_Emit.Next_Label (Ctx.E, "ucc_d");
                        Dn_Cp    : constant String := Pir_Emit.Next_Label (Ctx.E, "ucc_e");
                        Elem_T   : constant Node_Id := Array_Component_Type (Ret_T);
                        Elem_Sz  : constant Natural :=
                          (if DTI.Is_Bit_Packed then 1 else Elem_Storage_Size (Get_Type_Info (Ctx, Elem_T)));
                     begin
                        Dummy_R.Kind     := EK_Addr;
                        Dummy_R.Ada_Type := Ret_T;
                        Dummy_R.NDims    := ND;
                        for D in 1 .. ND loop
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy_R, D, F_Regs (D), L_Regs (D));
                        end loop;
                        A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, F_Regs, L_Regs, ND, Elem_Sz, Tot_E, Tot_B);
                        if DTI.Is_Bit_Packed then
                           declare
                              P7 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucp7");
                              Bs : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucbs");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, P7 & " = add.i64 " & To_String (Tot_E) & ", 7");
                              Pir_Emit.Emit_Inst (Ctx.E, Bs & " = shr.i64 " & P7 & ", 3");
                              Dst_B := To_Unbounded_String (Bs);
                           end;
                        else
                           Dst_B := Tot_B;
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Dst_B) & ", 1");
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_Sz & ", " & Pir_Emit.Img (Aln), "ptr", Dst_Ptr);
                        Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Dst_Ptr) & ", 0, " & Alloc_Sz & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, CP_B & " = min_s.i64 " & SSz_C & ", " & To_String (Dst_B));
                        Pir_Emit.Emit_Inst (Ctx.E, Has_Cp & " = cmp_gt_s.i64 " & CP_B & ", 0");
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Has_Cp & ", " & Do_Cp & ", " & Dn_Cp);
                        Pir_Emit.Emit_Label (Ctx.E, Do_Cp);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Dst_Ptr) & ", " & To_String (SrcP) & ", " & CP_B & ", align 1");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Dn_Cp);
                        Pir_Emit.Emit_Label (Ctx.E, Dn_Cp);
                        if DTI.Is_Bit_Packed then
                           -- Mask unused trailing bits in the final byte of a bit-packed target array
                           -- so bit counts that are not a multiple of 8 have canonical zero high bits.
                           declare
                              Rem_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucrem");
                              Has_Rem : constant String := Pir_Emit.Next_Reg (Ctx.E, "uchrm");
                              Do_Msk  : constant String := Pir_Emit.Next_Label (Ctx.E, "ucm_d");
                              Dn_Msk  : constant String := Pir_Emit.Next_Label (Ctx.E, "ucm_e");
                              Last_I  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uclbi");
                              Last_P  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uclbp");
                              Old_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "uclbv");
                              Rem8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucrem8");
                              One_Sh  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucos");
                              Msk8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucmk");
                              New_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "uclbn");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Rem_B & " = and.i64 " & To_String (Tot_E) & ", 7");
                              Pir_Emit.Emit_Inst (Ctx.E, Has_Rem & " = cmp_ne.i64 " & Rem_B & ", 0");
                              Pir_Emit.Emit_Term (Ctx.E, "br " & Has_Rem & ", " & Do_Msk & ", " & Dn_Msk);
                              Pir_Emit.Emit_Label (Ctx.E, Do_Msk);
                              Pir_Emit.Emit_Inst (Ctx.E, Last_I & " = sub.i64 " & To_String (Dst_B) & ", 1");
                              Pir_Emit.Emit_Inst (Ctx.E, Last_P & " = ptr_add.i64 " & To_String (Dst_Ptr) & ", " & Last_I);
                              Pir_Emit.Emit_Inst (Ctx.E, Old_B & " = load.i8 " & Last_P & ", align 1");
                              Pir_Emit.Emit_Inst (Ctx.E, Rem8 & " = trunc.i8 " & Rem_B);
                              Pir_Emit.Emit_Inst (Ctx.E, One_Sh & " = shl.i8 1, " & Rem8);
                              Pir_Emit.Emit_Inst (Ctx.E, Msk8 & " = sub.i8 " & One_Sh & ", 1");
                              Pir_Emit.Emit_Inst (Ctx.E, New_B & " = and.i8 " & Old_B & ", " & Msk8);
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & Last_P & ", align 1");
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & Dn_Msk);
                              Pir_Emit.Emit_Label (Ctx.E, Dn_Msk);
                           end;
                        end if;
                        Res.Kind          := EK_Slice;
                        Res.Reg           := Dst_Ptr;
                        Res.Ada_Type      := Ret_T;
                        Res.Pir_Type      := To_Unbounded_String ("ptr");
                        Res.Align         := Aln;
                        Res.NDims         := ND;
                        Res.First_Regs    := F_Regs;
                        Res.Last_Regs     := L_Regs;
                        Res.Is_Bit_Packed := DTI.Is_Bit_Packed;
                        return Res;
                     end;
                  end if;

                  declare
                     Dst      : constant String  := Pir_Emit.Next_Reg (Ctx.E, "ucd");
                     Dst_Pir  : constant String  := To_String (DTI.Pir_Type);
                     Pir_Bits : constant Natural := (if DTI.Kind = TK_Scalar then Int_Bits_Of_Pir (Dst_Pir) else 0);
                     Src_Pack : constant Boolean :=
                       (STI.Is_Bit_Packed or else SV.Is_Bit_Packed)
                       and then STI.Kind in TK_Constrained_Array | TK_Unconstrained_Array;
                  begin
                     Pir_Emit.Emit_Entry_Alloca
                       (Ctx.E, Dst & " = alloca.ptr " & Pir_Emit.Img (DSz) & ", align " & Pir_Emit.Img (Aln));
                     Pir_Emit.Emit_Inst (Ctx.E, "memset " & Dst & ", 0, " & Pir_Emit.Img (DSz) & ", align " & Pir_Emit.Img (Aln));

                     if Src_Pack and then DTI.Kind = TK_Scalar and then Pir_Bits > 0 then
                        -- Bit-packed array -> integer/fixed/enum scalar (RM 13.9, 13.3(55)):
                        -- Copy exact source bit count and sign-extend from Src_Bits when the
                        -- target subtype has a signed (two's-complement) representation, or
                        -- zero-extend/mask when unsigned or non-negative!
                        declare
                           ND       : constant Positive := Positive'Max (1, (if SV.NDims > 0 then SV.NDims else STI.NDims));
                           Src_EV   : Expr_Val := SV;
                           F_Regs   : Str_Array;
                           L_Regs   : Str_Array;
                           Tot_E    : Unbounded_String;
                           Tot_B    : Unbounded_String;
                           LV       : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucv");
                           Need_Sxt : Boolean := not DTI.Is_Unsigned;

                           procedure Probe_Signed_Lo (T : Node_Id; Found : in out Boolean) is
                              SI : Sem_Info_Rec;
                              DN : Node_Id;
                           begin
                              if Found or else not Node_Valid (T) then
                                 return;
                              end if;
                              SI := Get_Sem (Ctx.Sem.all, T);
                              if not SI.Has_Static_Lo then
                                 DN := First_Def_Name (T);
                                 if Node_Valid (DN) then
                                    SI := Get_Sem (Ctx.Sem.all, DN);
                                 end if;
                              end if;
                              if SI.Has_Static_Lo
                                and then SI.Static_Lo.Kind = A95_Univ.SV_Int
                                and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val)
                              then
                                 Found := True;
                                 if A95_Univ.To_I64 (SI.Static_Lo.Int_Val) >= 0 then
                                    Need_Sxt := False;
                                 end if;
                              end if;
                           end Probe_Signed_Lo;
                        begin
                           if not Node_Valid (Src_EV.Ada_Type) and then Natural (Formals.Length) >= 1 then
                              Src_EV.Ada_Type := Formals.Element (1).Param_Type;
                           end if;
                           for D in 1 .. ND loop
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Src_EV, D, F_Regs (D), L_Regs (D));
                           end loop;
                           A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, F_Regs, L_Regs, ND, 1, Tot_E, Tot_B);

                           if SV.Is_Bit_Packed and then Length (SV.Bit_Idx_Reg) > 0 then
                              -- Non-byte-aligned packed bit slice: extract min(Tot_E, Pir_Bits) bits
                              declare
                                 PB_Lim  : constant String := Emit_Int_Const (Ctx, Integer_64 (Pir_Bits), "i64", "ucpbl");
                                 NBits   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucnb");
                                 IV_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "uciv");
                                 Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ucb_h");
                                 Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ucb_b");
                                 End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ucb_e");
                                 Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucbi");
                                 Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucbc");
                                 S_Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsx");
                                 S_Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsb");
                                 S_Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucso");
                                 S_B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucs8");
                                 S_Ptr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsp");
                                 S_Val   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsv");
                                 S_Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsh");
                                 Bit     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucbt");
                                 D_Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucdb");
                                 D_Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucdo");
                                 D_B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucd8");
                                 D_Ptr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucdp");
                                 D_Old   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucdv");
                                 D_Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucds");
                                 D_New   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucdn");
                                 Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucbn");
                              begin
                                 Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, NBits & " = min_s.i64 " & To_String (Tot_E) & ", " & PB_Lim);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                                 Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                                 Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & NBits);
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                                 Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                                 Pir_Emit.Emit_Inst (Ctx.E, S_Idx & " = add.i64 " & To_String (SV.Bit_Idx_Reg) & ", " & Cur_I);
                                 Pir_Emit.Emit_Inst (Ctx.E, S_Byt & " = shr.i64 " & S_Idx & ", 3");
                                 Pir_Emit.Emit_Inst (Ctx.E, S_Bit & " = and.i64 " & S_Idx & ", 7");
                                 Pir_Emit.Emit_Inst (Ctx.E, S_B8 & " = trunc.i8 " & S_Bit);
                                 Pir_Emit.Emit_Inst (Ctx.E, S_Ptr & " = ptr_add.i64 " & To_String (SrcP) & ", " & S_Byt);
                                 Pir_Emit.Emit_Inst (Ctx.E, S_Val & " = load.i8 " & S_Ptr & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, S_Sh & " = shr.i8 " & S_Val & ", " & S_B8);
                                 Pir_Emit.Emit_Inst (Ctx.E, Bit & " = and.i8 " & S_Sh & ", 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, D_Byt & " = shr.i64 " & Cur_I & ", 3");
                                 Pir_Emit.Emit_Inst (Ctx.E, D_Bit & " = and.i64 " & Cur_I & ", 7");
                                 Pir_Emit.Emit_Inst (Ctx.E, D_B8 & " = trunc.i8 " & D_Bit);
                                 Pir_Emit.Emit_Inst (Ctx.E, D_Ptr & " = ptr_add.i64 " & Dst & ", " & D_Byt);
                                 Pir_Emit.Emit_Inst (Ctx.E, D_Old & " = load.i8 " & D_Ptr & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, D_Sh & " = shl.i8 " & Bit & ", " & D_B8);
                                 Pir_Emit.Emit_Inst (Ctx.E, D_New & " = or.i8 " & D_Old & ", " & D_Sh);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & D_New & ", " & D_Ptr & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                                 Pir_Emit.Emit_Label (Ctx.E, End_L);
                              end;
                           else
                              declare
                                 P7     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsp7");
                                 Src_B  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsbs");
                                 DSz_C  : constant String := Emit_Int_Const (Ctx, Integer_64 (DSz), "i64", "ucdsz");
                                 CP_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucscp");
                                 Has_Cp : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucshc");
                                 Do_Cp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ucsc_d");
                                 Dn_Cp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ucsc_e");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, P7 & " = add.i64 " & To_String (Tot_E) & ", 7");
                                 Pir_Emit.Emit_Inst (Ctx.E, Src_B & " = shr.i64 " & P7 & ", 3");
                                 Pir_Emit.Emit_Inst (Ctx.E, CP_B & " = min_s.i64 " & Src_B & ", " & DSz_C);
                                 Pir_Emit.Emit_Inst (Ctx.E, Has_Cp & " = cmp_gt_s.i64 " & CP_B & ", 0");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & Has_Cp & ", " & Do_Cp & ", " & Dn_Cp);
                                 Pir_Emit.Emit_Label (Ctx.E, Do_Cp);
                                 Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (SrcP) & ", " & CP_B & ", align 1");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Dn_Cp);
                                 Pir_Emit.Emit_Label (Ctx.E, Dn_Cp);
                              end;
                           end if;

                           Pir_Emit.Emit_Inst
                             (Ctx.E, LV & " = load." & Dst_Pir & " " & Dst & ", align " & Pir_Emit.Img (DTI.Align));

                           if DTI.Is_Float or else Dst_Pir = "ptr" then
                              Res.Kind     := EK_Scalar;
                              Res.Reg      := To_Unbounded_String (LV);
                              Res.Ada_Type := Ret_T;
                              Res.Pir_Type := DTI.Pir_Type;
                              Res.Align    := DTI.Align;
                              return Res;
                           end if;

                           if Need_Sxt then
                              declare
                                 Found_Lo : Boolean := False;
                              begin
                                 Probe_Signed_Lo (Ret_T, Found_Lo);
                                 if not Found_Lo and then Node_Valid (Ret_T) then
                                    Probe_Signed_Lo (Full_Type_Decl (Ret_T), Found_Lo);
                                 end if;
                                 if not Found_Lo and then Node_Valid (Ret_T) then
                                    Probe_Signed_Lo (Full_Type_Decl (Base_Type_Decl (Ret_T)), Found_Lo);
                                 end if;
                              end;
                           end if;

                           declare
                              V64    : constant String := Emit_Widen_To_I64 (Ctx, LV, Dst_Pir, Is_Unsigned => True);
                              PB_C   : constant String := Emit_Int_Const (Ctx, Integer_64 (Pir_Bits), "i64", "ucpb");
                              C64    : constant String := Emit_Int_Const (Ctx, 64, "i64", "uc64");
                              C1     : constant String := Emit_Int_Const (Ctx, 1, "i64", "uc1");
                              C63    : constant String := Emit_Int_Const (Ctx, 63, "i64", "uc63");
                              Gt0    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucgt0");
                              LtPB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucltp");
                              In_Rng : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucrng");
                              Raw_Sh : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucrsh");
                              Sh_Lo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsh1");
                              Sh_Amt : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsha");
                              Shl_V  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucshl");
                              Ext_V  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucext");
                              Fin64  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucfin");
                              Out_R  : Unbounded_String;
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Gt0 & " = cmp_gt_s.i64 " & To_String (Tot_E) & ", 0");
                              Pir_Emit.Emit_Inst (Ctx.E, LtPB & " = cmp_lt_s.i64 " & To_String (Tot_E) & ", " & PB_C);
                              Pir_Emit.Emit_Inst (Ctx.E, In_Rng & " = and.i8 " & Gt0 & ", " & LtPB);
                              Pir_Emit.Emit_Inst (Ctx.E, Raw_Sh & " = sub.i64 " & C64 & ", " & To_String (Tot_E));
                              Pir_Emit.Emit_Inst (Ctx.E, Sh_Lo & " = max_s.i64 " & Raw_Sh & ", " & C1);
                              Pir_Emit.Emit_Inst (Ctx.E, Sh_Amt & " = min_s.i64 " & Sh_Lo & ", " & C63);
                              Pir_Emit.Emit_Inst (Ctx.E, Shl_V & " = shl.i64 " & V64 & ", " & Sh_Amt);
                              if Need_Sxt then
                                 Pir_Emit.Emit_Inst (Ctx.E, Ext_V & " = sar.i64 " & Shl_V & ", " & Sh_Amt);
                              else
                                 Pir_Emit.Emit_Inst (Ctx.E, Ext_V & " = shr.i64 " & Shl_V & ", " & Sh_Amt);
                              end if;
                              Pir_Emit.Emit_Inst (Ctx.E, Fin64 & " = select.i64 " & In_Rng & ", " & Ext_V & ", " & V64);
                              Out_R := To_Unbounded_String
                                (Emit_Int_Convert (Ctx, Fin64, "i64", Dst_Pir, not Need_Sxt));
                              Res.Kind     := EK_Scalar;
                              Res.Reg      := Out_R;
                              Res.Ada_Type := Ret_T;
                              Res.Pir_Type := DTI.Pir_Type;
                              Res.Align    := DTI.Align;
                              return Res;
                           end;
                        end;
                     end if;

                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (SrcP) & ", " & Pir_Emit.Img (CSz) & ", align 1");
                     if DTI.Kind = TK_Constrained_Array and then DTI.Is_Bit_Packed and then DTI.NDims > 0 then
                        -- Mask unused trailing bits for statically-bounded bit-packed array target
                        declare
                           Tot_Bits   : Integer_64 := 1;
                           All_Static : Boolean    := True;
                        begin
                           for D in 1 .. DTI.NDims loop
                              if DTI.Dims (D).Is_Static then
                                 if DTI.Dims (D).Last >= DTI.Dims (D).First then
                                    Tot_Bits := Tot_Bits * (DTI.Dims (D).Last - DTI.Dims (D).First + 1);
                                 else
                                    Tot_Bits := 0;
                                 end if;
                              else
                                 All_Static := False;
                                 exit;
                              end if;
                           end loop;
                           if All_Static and then Tot_Bits > 0 and then (Tot_Bits mod 8) /= 0 then
                              declare
                                 Last_Byte : constant Natural := Natural ((Tot_Bits - 1) / 8);
                                 Rem_Bits  : constant Natural := Natural (Tot_Bits mod 8);
                                 Mask_Val  : constant Integer_64 := Integer_64 ((2 ** Rem_Bits) - 1);
                                 Last_P    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucslp");
                                 Old_B     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucslv");
                                 Msk_C     : constant String := Emit_Int_Const (Ctx, Mask_Val, "i8", "ucsmk");
                                 New_B     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucsln");
                              begin
                                 if Last_Byte < DSz then
                                    Pir_Emit.Emit_Inst (Ctx.E, Last_P & " = ptr_add.i64 " & Dst & ", " & Pir_Emit.Img (Last_Byte));
                                    Pir_Emit.Emit_Inst (Ctx.E, Old_B & " = load.i8 " & Last_P & ", align 1");
                                    Pir_Emit.Emit_Inst (Ctx.E, New_B & " = and.i8 " & Old_B & ", " & Msk_C);
                                    Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & Last_P & ", align 1");
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                     if DTI.Kind = TK_Scalar then
                        declare
                           LV : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucv");
                        begin
                           Pir_Emit.Emit_Inst
                             (Ctx.E, LV & " = load." & Dst_Pir & " " & Dst & ", align " & Pir_Emit.Img (DTI.Align));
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
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 2. Ada.Unchecked_Deallocation (RM 13.11.2: finalize + pool Deallocate)
      -- =====================================================================
      if Pkg_Path = "ada.unchecked_deallocation" or else Pkg_Path = "unchecked_deallocation" then
         Handled := True;
         declare
            function Find_Dealloc_Storage_Pool_Expr (T : Node_Id; Depth : Natural := 0) return Node_Id is
               Cur : Node_Id := (if Node_Valid (T) then Full_Type_Decl (Base_Type_Decl (T)) else Nil_Node_Id);

               function Scan_Slice (L : List_Slice; Target : Node_Id) return Node_Id is
                  T_Full : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Target));
               begin
                  for I in 1 .. List_Length (L) loop
                     declare
                        It : constant Node_Id  := List_Item (L, I);
                        IR : constant Node_Rec := Get_Node (It);
                     begin
                        if IR.Elem_Kind = A_Clause
                          and then Asis."=" (IR.Clause_Kind, Asis.A_Representation_Clause)
                          and then Asis."=" (IR.Rep_Clause_Kind, Asis.An_Attribute_Definition_Clause)
                          and then Node_Valid (IR.C1)
                          and then Get_Node (IR.C1).Expr_Kind = An_Attribute_Reference
                          and then Asis."=" (Get_Node (IR.C1).Attr_Kind, Asis.A_Storage_Pool_Attribute)
                          and then Node_Valid (IR.C2)
                        then
                           declare
                              Pfx_T  : constant Node_Id := Resolve_Type_Mark (Get_Node (IR.C1).C1);
                              P_Full : constant Node_Id :=
                                (if Node_Valid (Pfx_T) then Full_Type_Decl (Base_Type_Decl (Pfx_T)) else Nil_Node_Id);
                           begin
                              if P_Full = T_Full or else Pfx_T = Target then
                                 return IR.C2;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
                  return Nil_Node_Id;
               end Scan_Slice;
            begin
               if Depth > 8 then
                  return Nil_Node_Id;
               end if;
               for Step in 1 .. 16 loop
                  exit when not Node_Valid (Cur);
                  declare
                     Par : constant Node_Id := Get_Node (Cur).Parent;
                     Hit : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (Par) then
                        declare
                           PR : constant Node_Rec := Get_Node (Par);
                        begin
                           Hit := Scan_Slice (PR.L1, Cur);
                           if not Node_Valid (Hit) then
                              Hit := Scan_Slice (PR.L2, Cur);
                           end if;
                           if not Node_Valid (Hit) then
                              Hit := Scan_Slice (PR.L3, Cur);
                           end if;
                           if not Node_Valid (Hit) then
                              Hit := Scan_Slice (PR.L4, Cur);
                           end if;
                           if Node_Valid (Hit) then
                              if Get_Node (Hit).Elem_Kind = An_Expression
                                and then Get_Node (Hit).Expr_Kind = An_Attribute_Reference
                                and then Asis."=" (Get_Node (Hit).Attr_Kind, Asis.A_Storage_Pool_Attribute)
                                and then Node_Valid (Get_Node (Hit).C1)
                              then
                                 return Find_Dealloc_Storage_Pool_Expr
                                   (Resolve_Type_Mark (Get_Node (Hit).C1), Depth + 1);
                              end if;
                              return Hit;
                           end if;
                        end;
                     end if;
                  end;
                  declare
                     C2 : constant Node_Id := Get_Node (Cur).C2;
                  begin
                     if Node_Valid (C2)
                       and then Get_Node (C2).Elem_Kind = A_Definition
                       and then Get_Node (C2).Def_Kind = A_Type_Definition
                       and then Get_Node (C2).Type_Kind = A_Derived_Type_Definition
                       and then Node_Valid (Get_Node (C2).C1)
                     then
                        declare
                           Sub : Node_Id := Get_Node (C2).C1;
                        begin
                           if Get_Node (Sub).Elem_Kind = A_Definition
                             and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (Sub).C1)
                           then
                              Sub := Get_Node (Sub).C1;
                           end if;
                           declare
                              Nxt : constant Node_Id := Resolve_Type_Mark (Sub);
                              NF  : constant Node_Id :=
                                (if Node_Valid (Nxt) then Full_Type_Decl (Base_Type_Decl (Nxt)) else Nil_Node_Id);
                           begin
                              exit when not Node_Valid (NF) or else NF = Cur;
                              Cur := NF;
                           end;
                        end;
                     else
                        exit;
                     end if;
                  end;
               end loop;
               return Nil_Node_Id;
            end Find_Dealloc_Storage_Pool_Expr;

            function Find_Pool_Deallocate_Subp (Pool_T : Node_Id) return Node_Id is
               Cur : Node_Id := (if Node_Valid (Pool_T) then Full_Type_Decl (Base_Type_Decl (Pool_T)) else Nil_Node_Id);

               function Scan_Decls (L : List_Slice; Spec_T : Node_Id) return Node_Id is
                  U_Spec : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Spec_T));
               begin
                  for I in 1 .. List_Length (L) loop
                     declare
                        PD : constant Node_Id  := List_Item (L, I);
                        PR : constant Node_Rec := Get_Node (PD);
                     begin
                        if PR.Elem_Kind = A_Declaration
                          and then PR.Decl_Kind in
                            A_Procedure_Declaration | A_Procedure_Body_Declaration | A_Procedure_Renaming_Declaration
                        then
                           declare
                              DN : constant Node_Id := First_Def_Name (PD);
                           begin
                              if Node_Valid (DN) and then To_Lower (Name_Text (Get_Node (DN).Name)) = "deallocate" then
                                 declare
                                    P_Cnt : Natural := 0;
                                    Match : Boolean := False;
                                 begin
                                    for J in 1 .. List_Length (PR.L2) loop
                                       declare
                                          PS  : constant Node_Id  := List_Item (PR.L2, J);
                                          PSR : constant Node_Rec := Get_Node (PS);
                                       begin
                                          if P_Cnt = 0 then
                                             declare
                                                PT_Raw : constant Node_Id := Resolve_Type_Mark (PSR.C1);
                                                PT     : constant Node_Id :=
                                                  (if Node_Valid (PT_Raw) then Full_Type_Decl (Base_Type_Decl (PT_Raw))
                                                   elsif Node_Valid (PSR.Sem_Type) then Full_Type_Decl (Base_Type_Decl (PSR.Sem_Type))
                                                   else Nil_Node_Id);
                                             begin
                                                Match := (Node_Valid (PT) and then PT = U_Spec);
                                             end;
                                          end if;
                                          P_Cnt := P_Cnt + List_Length (PSR.L1);
                                       end;
                                    end loop;
                                    if Match and then P_Cnt = 4 then
                                       return PD;
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
                  return Nil_Node_Id;
               end Scan_Decls;
            begin
               for Step in 1 .. 16 loop
                  exit when not Node_Valid (Cur);
                  declare
                     Par : constant Node_Id := Get_Node (Cur).Parent;
                     Hit : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (Par) then
                        declare
                           PR : constant Node_Rec := Get_Node (Par);
                        begin
                           Hit := Scan_Decls (PR.L1, Cur);
                           if not Node_Valid (Hit) then
                              Hit := Scan_Decls (PR.L2, Cur);
                           end if;
                           if not Node_Valid (Hit) then
                              Hit := Scan_Decls (PR.L3, Cur);
                           end if;
                           if Node_Valid (Hit) then
                              return Hit;
                           end if;
                        end;
                     end if;
                  end;
                  declare
                     CR  : constant Node_Rec := Get_Node (Cur);
                     C2  : constant Node_Id  := CR.C2;
                     Sub : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (C2)
                       and then Get_Node (C2).Elem_Kind = A_Definition
                       and then Get_Node (C2).Def_Kind = A_Type_Definition
                       and then Get_Node (C2).Type_Kind in
                         A_Derived_Record_Extension_Definition | A_Derived_Type_Definition
                       and then Node_Valid (Get_Node (C2).C1)
                     then
                        Sub := Get_Node (C2).C1;
                     elsif CR.Elem_Kind = A_Declaration
                       and then CR.Decl_Kind = A_Private_Extension_Declaration
                       and then Node_Valid (CR.C1)
                     then
                        Sub := CR.C1;
                     end if;
                     exit when not Node_Valid (Sub);
                     if Get_Node (Sub).Elem_Kind = A_Definition
                       and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (Sub).C1)
                     then
                        Sub := Get_Node (Sub).C1;
                     end if;
                     declare
                        Nxt : constant Node_Id := Resolve_Type_Mark (Sub);
                        NF  : constant Node_Id :=
                          (if Node_Valid (Nxt) then Full_Type_Decl (Base_Type_Decl (Nxt)) else Nil_Node_Id);
                     begin
                        exit when not Node_Valid (NF) or else NF = Cur;
                        Cur := NF;
                     end;
                  end;
               end loop;
               return Nil_Node_Id;
            end Find_Pool_Deallocate_Subp;

            XE        : constant Node_Id := (if Natural (Formals.Length) >= 1 then Effective_Actual (Formals.Element (1)) else Nil_Node_Id);
            LV        : constant Expr_Val := Emit_LValue (Ctx, XE);
            Des_T     : constant Node_Id := Designated_Type (LV.Ada_Type);
            Pool_Expr : constant Node_Id := Find_Dealloc_Storage_Pool_Expr (LV.Ada_Type);
            Ptr_V     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fp");
            NZ        : constant String := Pir_Emit.Next_Reg (Ctx.E, "nz");
            Do_F      : constant String := Pir_Emit.Next_Label (Ctx.E, "dofree");
            Done      : constant String := Pir_Emit.Next_Label (Ctx.E, "freedone");
            Dummy     : Unbounded_String;
            Did_Pool  : Boolean := False;
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Ptr_V & " = load.ptr " & To_String (LV.Reg) & ", align 8");
            Pir_Emit.Emit_Inst (Ctx.E, NZ & " = cmp_ne.ptr " & Ptr_V & ", null");
            Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Do_F & ", " & Done);
            Pir_Emit.Emit_Label (Ctx.E, Do_F);
            if Node_Valid (Des_T) then
               Emit_Call_Or_Invoke (Ctx, "@__ada_fin_unregister", Ptr_V, "void", Dummy, Nounwind => True);
               A95_CG_Expr.Composite.Emit_Deep_Finalize (Ctx, Ptr_V, Des_T);
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, " & To_String (LV.Reg) & ", align 8");
            if Node_Valid (Pool_Expr) then
               declare
                  Pool_V     : constant Expr_Val := Emit_LValue (Ctx, Pool_Expr);
                  Dealloc_FN : constant Node_Id :=
                    (if Node_Valid (Pool_V.Ada_Type) then Find_Pool_Deallocate_Subp (Pool_V.Ada_Type) else Nil_Node_Id);
               begin
                  if Node_Valid (Dealloc_FN) and then Length (Pool_V.Reg) > 0 then
                     declare
                        SInfo       : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Dealloc_FN);
                        Des_TI      : constant Type_Info :=
                          (if Node_Valid (Des_T) then Get_Type_Info (Ctx, Des_T) else Type_Info'(others => <>));
                        Dealloc_Ptr : Unbounded_String := To_Unbounded_String (Ptr_V);
                        Free_Desc   : Boolean := False;
                        Size_I64    : Unbounded_String := To_Unbounded_String ("1");
                        Align_I64   : Unbounded_String := To_Unbounded_String ("1");
                        Addr_I64    : constant String := Pir_Emit.Next_Reg (Ctx.E, "spdi");
                        SL_Pfx      : Unbounded_String := Null_Unbounded_String;
                     begin
                        if Node_Valid (Des_T)
                          and then (Des_TI.Kind = TK_Unconstrained_Array
                                    or else (Des_TI.Kind = TK_Constrained_Array and then Des_TI.Is_Dynamic))
                        then
                           declare
                              ND      : constant Positive := Positive'Max (1, Des_TI.NDims);
                              Elem_T  : constant Node_Id := Array_Component_Type (Des_T);
                              Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                              Elem_Sz : constant Natural := Elem_Storage_Size (Elem_TI);
                              Elem_Al : constant Positive := Positive'Max (1, Elem_Storage_Align (Elem_TI));
                              Arr_V   : Expr_Val;
                              Tot_E   : Unbounded_String;
                              Tot_B   : Unbounded_String;
                              Max_Sz  : constant String := Pir_Emit.Next_Reg (Ctx.E, "spdsz");
                           begin
                              A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Ptr_V, Des_T, Arr_V);
                              A95_CG_Expr.Arrays.Emit_Array_Byte_Size
                                (Ctx, Arr_V.First_Regs, Arr_V.Last_Regs, ND, Elem_Sz, Tot_E, Tot_B);
                              Pir_Emit.Emit_Inst (Ctx.E, Max_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                              Dealloc_Ptr := Arr_V.Reg;
                              Size_I64    := To_Unbounded_String (Max_Sz);
                              Align_I64   := To_Unbounded_String (Pir_Emit.Img (Elem_Al));
                              Free_Desc   := True;
                           end;
                        elsif Node_Valid (Des_T)
                          and then (Des_TI.Kind = TK_Class_Wide or else Is_Class_Wide (Des_T))
                        then
                           declare
                              Obj_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "spdt");
                              Dyn_Sz  : Unbounded_String;
                              Max_Sz  : constant String := Pir_Emit.Next_Reg (Ctx.E, "spdsz");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Obj_Tag & " = load.ptr " & Ptr_V & ", align 8");
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tag_size", Obj_Tag, "i64", Dyn_Sz, Nounwind => True);
                              Pir_Emit.Emit_Inst (Ctx.E, Max_Sz & " = max_s.i64 " & To_String (Dyn_Sz) & ", 8");
                              Size_I64  := To_Unbounded_String (Max_Sz);
                              Align_I64 := To_Unbounded_String ("8");
                           end;
                        elsif Node_Valid (Des_T)
                          and then (Des_TI.Kind = TK_Task or else Is_Task_Type (Des_T))
                        then
                           Size_I64  := To_Unbounded_String ("8");
                           Align_I64 := To_Unbounded_String ("8");
                        elsif Node_Valid (Des_T) then
                           declare
                              Sz : constant Positive := (if Des_TI.Byte_Size > 0 then Des_TI.Byte_Size else 1);
                              Al : constant Positive := Positive'Max (1, Des_TI.Align);
                           begin
                              Size_I64  := To_Unbounded_String (Pir_Emit.Img (Sz));
                              Align_I64 := To_Unbounded_String (Pir_Emit.Img (Al));
                           end;
                        end if;
                        Ensure_Extern_Subp (Ctx, SInfo);
                        if SInfo.Needs_SL and then not SInfo.Is_C_Import then
                           SL_Pfx := To_Unbounded_String (Compute_Static_Link (Ctx, SInfo.Parent_Subp) & ", ");
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, Addr_I64 & " = ptrtoint.i64 " & To_String (Dealloc_Ptr));
                        Emit_Call_Or_Invoke
                          (Ctx, To_String (SInfo.Pir_Name),
                           To_String (SL_Pfx) & To_String (Pool_V.Reg) & ", " & Addr_I64
                           & ", " & To_String (Size_I64) & ", " & To_String (Align_I64),
                           "void", Dummy);
                        if Free_Desc then
                           Emit_Call_Or_Invoke (Ctx, "@__ada_free", Ptr_V, "void", Dummy, Nounwind => True);
                        end if;
                        Did_Pool := True;
                     end;
                  end if;
               end;
            end if;
            if not Did_Pool then
               Emit_Call_Or_Invoke (Ctx, "@__ada_free", Ptr_V, "void", Dummy, Nounwind => True);
            end if;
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
            function Is_Wide_C_Array (T : Node_Id) return Boolean is
               CT : constant Node_Id := Array_Component_Type (T);
            begin
               if Node_Valid (CT) then
                  return Elem_Storage_Size (Get_Type_Info (Ctx, CT)) = 2;
               end if;
               return False;
            end Is_Wide_C_Array;

            procedure Emit_Find_Nul
              (Ptr_R, Len64 : String;
               Is_Wide      : Boolean;
               Out_Idx64    : out Unbounded_String;
               Out_Found    : out Unbounded_String)
            is
               CTy  : constant String := (if Is_Wide then "i16" else "i8");
               CAl  : constant String := (if Is_Wide then "2" else "1");
               Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "cn_lp");
               Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "cn_bd");
               Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "cn_dn");
               Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cni");
               Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnc");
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
               declare
                  EP : constant String := Emit_Char_Ptr (Ctx, Ptr_R, Idx, Is_Wide);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Ch  & " = load." & CTy & " " & EP & ", align " & CAl);
               end;
               Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq." & CTy & " " & Ch & ", 0");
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
                  AV      : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  Is_Wide : constant Boolean  := Is_Wide_C_Array (AV.Ada_Type);
                  SP, SL, NIdx, NFnd : Unbounded_String;
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Emit_Find_Nul (To_String (SP), To_String (SL), Is_Wide, NIdx, NFnd);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := NFnd;
                  return Res;
               end;
            elsif Subp_Low = "length" then
               Handled := True;
               declare
                  AV      : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  Is_Wide : constant Boolean  := Is_Wide_C_Array (AV.Ada_Type);
                  SP, SL, NIdx, NFnd : Unbounded_String;
                  NotF : constant String := Pir_Emit.Next_Reg (Ctx.E, "cnnf");
                  RTI  : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
                  PT   : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i64");
               begin
                  Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                  Emit_Find_Nul (To_String (SP), To_String (SL), Is_Wide, NIdx, NFnd);
                  Pir_Emit.Emit_Inst (Ctx.E, NotF & " = cmp_eq.i8 " & To_String (NFnd) & ", 0");
                  Emit_Check_Fail_If (Ctx, NotF, "@__ada_exc_terminator_error");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String (PT); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (NIdx), "i64", PT, True));
                  return Res;
               end;
            elsif Subp_Low = "to_c" then
               Handled := True;
               declare
                  IE_N : constant Node_Id := Formal_By_Name (Formals, "item");
                  IE   : constant Node_Id :=
                    (if Node_Valid (IE_N) then IE_N
                     elsif not Formals.Is_Empty then Effective_Actual (Formals.Element (1))
                     else Nil_Node_Id);
                  IV   : constant Expr_Val := Emit_Expr (Ctx, IE);
               begin
                  if Is_Func and then IV.Kind = EK_Scalar then
                     Res := IV;
                     Res.Ada_Type := Ret_T;
                     return Res;
                  else
                     declare
                        Is_Wide : constant Boolean := Is_Wide_C_Array (IV.Ada_Type);
                        CTy     : constant String  := (if Is_Wide then "i16" else "i8");
                        CAl     : constant String  := (if Is_Wide then "2" else "1");
                        C_Aln   : constant Natural := (if Is_Wide then 2 else 1);
                        AE_N    : constant Node_Id := Formal_By_Name (Formals, "append_nul");
                        AE      : constant Node_Id :=
                          (if Node_Valid (AE_N) then AE_N
                           elsif Is_Func and then Natural (Formals.Length) >= 2 then Effective_Actual (Formals.Element (2))
                           elsif not Is_Func and then Natural (Formals.Length) >= 4 then Effective_Actual (Formals.Element (4))
                           else Nil_Node_Id);
                        AppN    : constant String  :=
                          (if Node_Valid (AE) then To_String (Emit_Expr (Ctx, AE).Reg) else "1");
                        App64   : constant String  := Emit_Int_Convert (Ctx, AppN, "i8", "i64", True);
                        SP, SL  : Unbounded_String;
                        Tot     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctot");
                        DoN     : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_n");
                        DnN     : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_d");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                        Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & To_String (SL) & ", " & App64);
                        declare
                           SLB  : constant String := Emit_Byte_Len (Ctx, To_String (SL), Is_Wide);
                           TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                        begin
                           if Is_Func then
                              declare
                                 Buf  : Unbounded_String;
                                 Last : constant String := Pir_Emit.Next_Reg (Ctx.E, "clst");
                                 Z64  : constant String := Emit_Int_Const (Ctx, 0, "i64", "cz");
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", TotB & ", " & CAl, "ptr", Buf, Nounwind => True);
                                 Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (SP) & ", " & SLB & ", align " & CAl);
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & AppN & ", " & DoN & ", " & DnN);
                                 Pir_Emit.Emit_Label (Ctx.E, DoN);
                                 declare
                                    NulP : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), To_String (SL), Is_Wide);
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " 0, " & NulP & ", align " & CAl);
                                 end;
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnN);
                                 Pir_Emit.Emit_Label (Ctx.E, DnN);
                                 Pir_Emit.Emit_Inst (Ctx.E, Last & " = sub.i64 " & Tot & ", 1");
                                 Res.Kind := EK_Slice;
                                 Res.Reg := Buf;
                                 Res.Ada_Type := Ret_T;
                                 Res.Pir_Type := To_Unbounded_String ("ptr");
                                 Res.Align := C_Aln;
                                 Res.NDims := 1;
                                 Res.First_Regs (1) := To_Unbounded_String (Z64);
                                 Res.Last_Regs (1)  := To_Unbounded_String (Last);
                                 return Res;
                              end;
                           else
                              declare
                                 TE_N : constant Node_Id := Formal_By_Name (Formals, "target");
                                 CE_N : constant Node_Id := Formal_By_Name (Formals, "count");
                                 TL   : constant Expr_Val := Emit_LValue
                                   (Ctx, (if Node_Valid (TE_N) then TE_N else Effective_Actual (Formals.Element (2))));
                                 CL   : constant Expr_Val := Emit_LValue
                                   (Ctx, (if Node_Valid (CE_N) then CE_N else Effective_Actual (Formals.Element (3))));
                                 TP, TLen : Unbounded_String;
                                 Too : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctoo");
                                 CTI : constant Type_Info := Get_Type_Info (Ctx, CL.Ada_Type);
                              begin
                                 Get_Str_Ptr_Len64 (Ctx, TL, TP, TLen);
                                 Pir_Emit.Emit_Inst (Ctx.E, Too & " = cmp_gt_s.i64 " & Tot & ", " & To_String (TLen));
                                 Emit_Check_Fail_If (Ctx, Too, Constraint_Error_Tag (Ctx));
                                 Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (TP) & ", " & To_String (SP) & ", " & SLB & ", align " & CAl);
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & AppN & ", " & DoN & ", " & DnN);
                                 Pir_Emit.Emit_Label (Ctx.E, DoN);
                                 declare
                                    NulP : constant String := Emit_Char_Ptr (Ctx, To_String (TP), To_String (SL), Is_Wide);
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " 0, " & NulP & ", align " & CAl);
                                 end;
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
                     end;
                  end if;
               end;
            elsif Subp_Low = "to_ada" then
               Handled := True;
               declare
                  IE_N : constant Node_Id := Formal_By_Name (Formals, "item");
                  IE   : constant Node_Id :=
                    (if Node_Valid (IE_N) then IE_N
                     elsif not Formals.Is_Empty then Effective_Actual (Formals.Element (1))
                     else Nil_Node_Id);
                  IV   : constant Expr_Val := Emit_Expr (Ctx, IE);
               begin
                  if Is_Func and then IV.Kind = EK_Scalar then
                     Res := IV;
                     Res.Ada_Type := Ret_T;
                     return Res;
                  else
                     declare
                        Is_Wide : constant Boolean := Is_Wide_C_Array (IV.Ada_Type);
                        CAl     : constant String  := (if Is_Wide then "2" else "1");
                        TE_N    : constant Node_Id := Formal_By_Name (Formals, "trim_nul");
                        TE      : constant Node_Id :=
                          (if Node_Valid (TE_N) then TE_N
                           elsif Is_Func and then Natural (Formals.Length) >= 2 then Effective_Actual (Formals.Element (2))
                           elsif not Is_Func and then Natural (Formals.Length) >= 4 then Effective_Actual (Formals.Element (4))
                           else Nil_Node_Id);
                        TrmN    : constant String  :=
                          (if Node_Valid (TE) then To_String (Emit_Expr (Ctx, TE).Reg) else "1");
                        SP, SL, NIdx, NFnd : Unbounded_String;
                        NotF    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tanf");
                        Need    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tand");
                        OutL    : constant String := Pir_Emit.Next_Reg (Ctx.E, "taol");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                        Emit_Find_Nul (To_String (SP), To_String (SL), Is_Wide, NIdx, NFnd);
                        Pir_Emit.Emit_Inst (Ctx.E, NotF & " = cmp_eq.i8 " & To_String (NFnd) & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, Need & " = and.i8 " & TrmN & ", " & NotF);
                        Emit_Check_Fail_If (Ctx, Need, "@__ada_exc_terminator_error");
                        Pir_Emit.Emit_Inst (Ctx.E, OutL & " = select.i64 " & TrmN & ", " & To_String (NIdx) & ", " & To_String (SL));
                        declare
                           OutB : constant String := Emit_Byte_Len (Ctx, OutL, Is_Wide);
                        begin
                           if Is_Func then
                              declare
                                 Buf : Unbounded_String;
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", OutB & ", " & CAl, "ptr", Buf, Nounwind => True);
                                 Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (SP) & ", " & OutB & ", align " & CAl);
                                 return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, OutL, "i64", "i32", False), Is_Wide);
                              end;
                           else
                              declare
                                 TGE_N : constant Node_Id := Formal_By_Name (Formals, "target");
                                 CE_N  : constant Node_Id := Formal_By_Name (Formals, "count");
                                 TL    : constant Expr_Val := Emit_LValue
                                   (Ctx, (if Node_Valid (TGE_N) then TGE_N else Effective_Actual (Formals.Element (2))));
                                 CL    : constant Expr_Val := Emit_LValue
                                   (Ctx, (if Node_Valid (CE_N) then CE_N else Effective_Actual (Formals.Element (3))));
                                 TP, TLen : Unbounded_String;
                                 Too : constant String := Pir_Emit.Next_Reg (Ctx.E, "tatoo");
                                 CTI : constant Type_Info := Get_Type_Info (Ctx, CL.Ada_Type);
                              begin
                                 Get_Str_Ptr_Len64 (Ctx, TL, TP, TLen);
                                 Pir_Emit.Emit_Inst (Ctx.E, Too & " = cmp_gt_s.i64 " & OutL & ", " & To_String (TLen));
                                 Emit_Check_Fail_If (Ctx, Too, Constraint_Error_Tag (Ctx));
                                 Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (TP) & ", " & To_String (SP) & ", " & OutB & ", align " & CAl);
                                 declare
                                    CV : constant String := Emit_Int_Convert (Ctx, OutL, "i64", To_String (CTI.Pir_Type), False);
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, "store." & To_String (CTI.Pir_Type) & " " & CV & ", " & To_String (CL.Reg) & ", align " & Pir_Emit.Img (CTI.Align));
                                 end;
                                 return Res;
                              end;
                           end if;
                        end;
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
            begin
               Pir_Emit.Add_Data_Decl
                 (Ctx.E, "@__ada_exc_dereference_error",
                  "extern @__ada_exc_dereference_error = data [1 x i8]");
               return "@__ada_exc_dereference_error";
            end Deref_Err_Tag;

            function Update_Err_Tag return String is
               Sym : constant String := "@exc_interfaces__c__strings_update_error";
            begin
               Pir_Emit.Add_Data_Decl
                 (Ctx.E, Sym,
                  "weak " & Sym & " = data align 1 { ""INTERFACES.C.STRINGS.UPDATE_ERROR"", 0 }");
               return Sym;
            end Update_Err_Tag;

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
                        LV   : constant Expr_Val := Emit_Expr (Ctx, LE);
                        L64  : constant String := Emit_Int_Convert (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), "i64", True);
                        MinL : constant String := Pir_Emit.Next_Reg (Ctx.E, "csvm");
                     begin
                        if Is_Str then
                           Pir_Emit.Emit_Inst (Ctx.E, MinL & " = min_s.i64 " & To_String (Len64) & ", " & L64);
                           Len64 := To_Unbounded_String (MinL);
                        else
                           -- RM B.3.1(34-35): Value (Item, Length) returning char_array raises
                           -- Constraint_Error if Length = 0, else returns min(Strlen(Item) + 1, Length).
                           declare
                              IsZ0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csvl0");
                              Plus1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csv1");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, IsZ0 & " = cmp_eq.i64 " & L64 & ", 0");
                              Emit_Check_Fail_If (Ctx, IsZ0, Constraint_Error_Tag (Ctx));
                              Pir_Emit.Emit_Inst (Ctx.E, Plus1 & " = add.i64 " & To_String (Len64) & ", 1");
                              Pir_Emit.Emit_Inst (Ctx.E, MinL  & " = min_s.i64 " & Plus1 & ", " & L64);
                              Len64 := To_Unbounded_String (MinL);
                           end;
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
            elsif Subp_Low = "update" then
               Handled := True;
               declare
                  IV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "item"));
                  OV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "offset"));
                  Src_E : constant Node_Id  :=
                    (if Node_Valid (Formal_By_Name (Formals, "chars"))
                     then Formal_By_Name (Formals, "chars")
                     else Formal_By_Name (Formals, "str"));
                  SV    : constant Expr_Val := Emit_Expr (Ctx, Src_E);
                  CE    : constant Node_Id  := Formal_By_Name (Formals, "check");
                  Chk   : constant String   :=
                    (if Node_Valid (CE) then To_String (Emit_Expr (Ctx, CE).Reg) else "1");
                  Ptr   : constant String   := Emit_Int_Convert (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), "ptr", True);
                  Off64 : constant String   := Emit_Int_Convert (Ctx, To_String (OV.Reg), To_String (OV.Pir_Type), "i64", True);
                  IsZ   : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csuz");
                  SP, SL : Unbounded_String;
                  SL32  : Unbounded_String;
                  CurL  : Unbounded_String;
                  O_Gt  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csuo");
                  RemL  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csur");
                  L_Gt  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csul");
                  Over  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csuv");
                  Bad   : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csub");
                  HasB  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csuh");
                  DoCp  : constant String   := Pir_Emit.Next_Label (Ctx.E, "csu_c");
                  DnCp  : constant String   := Pir_Emit.Next_Label (Ctx.E, "csu_d");
                  DstP  : constant String   := Pir_Emit.Next_Reg (Ctx.E, "csud");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.ptr " & Ptr & ", null");
                  Emit_Check_Fail_If (Ctx, IsZ, Deref_Err_Tag);
                  Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", Ptr, "i32", SL32, Nounwind => True);
                  CurL := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (SL32), "i32", True));
                  -- RM B.3.1(46-50): If Check and Offset + Len > Strlen(Item), raise Update_Error
                  Pir_Emit.Emit_Inst (Ctx.E, O_Gt & " = cmp_gt_u.i64 " & Off64 & ", " & To_String (CurL));
                  Pir_Emit.Emit_Inst (Ctx.E, RemL & " = sub.i64 " & To_String (CurL) & ", " & Off64);
                  Pir_Emit.Emit_Inst (Ctx.E, L_Gt & " = cmp_gt_u.i64 " & To_String (SL) & ", " & RemL);
                  Pir_Emit.Emit_Inst (Ctx.E, Over & " = or.i8 " & O_Gt & ", " & L_Gt);
                  Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = and.i8 " & Chk & ", " & Over);
                  Emit_Check_Fail_If (Ctx, Bad, Update_Err_Tag);
                  Pir_Emit.Emit_Inst (Ctx.E, HasB & " = cmp_gt_s.i64 " & To_String (SL) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & HasB & ", " & DoCp & ", " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DoCp);
                  Pir_Emit.Emit_Inst (Ctx.E, DstP & " = ptr_add.i64 " & Ptr & ", " & Off64);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DstP & ", " & To_String (SP) & ", " & To_String (SL) & ", align 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DnCp);
                  return Res;
               end;
            end if;
         end;
      end if;

      -- 4d. Interfaces.C.Pointers (RM B.3.2 generic package)
      if Pkg_Path = "interfaces.c.pointers" then
         declare
            function Ptr_Err_Tag return String is
               Pkg : constant Node_Id := Get_Node (Eff_Decl).Parent;
            begin
               if Node_Valid (Pkg) then
                  for I in 1 .. List_Length (Get_Node (Pkg).L2) loop
                     declare
                        D  : constant Node_Id := List_Item (Get_Node (Pkg).L2, I);
                        DN : constant Node_Id := First_Def_Name (D);
                     begin
                        if Get_Node (D).Decl_Kind = An_Exception_Declaration
                          and then Node_Valid (DN)
                          and then To_Lower (Name_Text (Get_Node (DN).Name)) = "pointer_error"
                        then
                           return Get_Exc_Tag (Ctx, D);
                        end if;
                     end;
                  end loop;
               end if;
               Pir_Emit.Add_Data_Decl
                 (Ctx.E, "@__ada_exc_pointer_error",
                  "extern @__ada_exc_pointer_error = data [1 x i8]");
               return "@__ada_exc_pointer_error";
            end Ptr_Err_Tag;

            function Deref_Err_Tag return String is
            begin
               Pir_Emit.Add_Data_Decl
                 (Ctx.E, "@__ada_exc_dereference_error",
                  "extern @__ada_exc_dereference_error = data [1 x i8]");
               return "@__ada_exc_dereference_error";
            end Deref_Err_Tag;

            function Elem_Type_From_Ptr (PT : Node_Id) return Node_Id is
            begin
               if Node_Valid (PT) and then Is_Access (PT) then
                  return Designated_Type (PT);
               end if;
               return Char_T;
            end Elem_Type_From_Ptr;

            procedure Emit_Ptr_Null_Check (P : String) is
               IsN : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpn");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, IsN & " = cmp_eq.ptr " & P & ", null");
               Emit_Check_Fail_If (Ctx, IsN, Ptr_Err_Tag);
            end Emit_Ptr_Null_Check;

            procedure Emit_Deref_Null_Check (P : String) is
               IsN : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpdn");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, IsN & " = cmp_eq.ptr " & P & ", null");
               Emit_Check_Fail_If (Ctx, IsN, Deref_Err_Tag);
            end Emit_Deref_Null_Check;

            function Emit_Elem_Eq (Ptr_E : String; Term_V : Expr_Val; ETI : Type_Info; Elem_Sz : Natural) return String is
            begin
               if ETI.Kind = TK_Scalar then
                  declare
                     STy : constant String := Elem_Storage_Pir_Type (Ctx, ETI);
                     Al  : constant Natural := Natural'Max (1, Elem_Storage_Align (ETI));
                     LV  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpe");
                     TV  : constant String :=
                       (if ETI.Is_Float then To_String (Term_V.Reg)
                        else Emit_Int_Convert (Ctx, To_String (Term_V.Reg), To_String (Term_V.Pir_Type), STy, ETI.Is_Unsigned));
                     Eq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpq");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, LV & " = load." & STy & " " & Ptr_E & ", align " & Pir_Emit.Img (Al));
                     if ETI.Is_Float then
                        Pir_Emit.Emit_Inst (Ctx.E, Eq & " = fcmp_oeq." & STy & " " & LV & ", " & TV);
                     else
                        Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq." & STy & " " & LV & ", " & TV);
                     end if;
                     return Eq;
                  end;
               else
                  -- Byte-wise equality loop for composite elements
                  declare
                     Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "cme_l");
                     Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "cme_b");
                     Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "cme_d");
                     Bi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmbi");
                     Cc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmbc");
                     P1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmp1");
                     P2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmp2");
                     B1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmb1");
                     B2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmb2");
                     Ne  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmne");
                     Nx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmnx");
                     ResB : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmr");
                  begin
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                     Pir_Emit.Emit_Label (Ctx.E, Lp, Bi & ": i64");
                     Pir_Emit.Emit_Inst (Ctx.E, Cc & " = cmp_lt_s.i64 " & Bi & ", " & Pir_Emit.Img (Elem_Sz));
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Cc & ", " & Bd & ", " & Dn & "(1)");
                     Pir_Emit.Emit_Label (Ctx.E, Bd);
                     Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & Ptr_E & ", " & Bi);
                     Pir_Emit.Emit_Inst (Ctx.E, P2 & " = ptr_add.i64 " & To_String (Term_V.Reg) & ", " & Bi);
                     Pir_Emit.Emit_Inst (Ctx.E, B1 & " = load.i8 " & P1 & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load.i8 " & P2 & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Ne & " = cmp_ne.i8 " & B1 & ", " & B2);
                     Pir_Emit.Emit_Inst (Ctx.E, Nx & " = add.i64 " & Bi & ", 1");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Ne & ", " & Dn & "(0), " & Lp & "(" & Nx & ")");
                     Pir_Emit.Emit_Label (Ctx.E, Dn, ResB & ": i8");
                     return ResB;
                  end;
               end if;
            end Emit_Elem_Eq;

            function Emit_Virt_Len (Ref_P : String; Term_V : Expr_Val; ETI : Type_Info; Elem_Sz : Natural) return String is
               Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "cvl_l");
               Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "cvl_d");
               Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "cvli");
               Off : constant String := Pir_Emit.Next_Reg (Ctx.E, "cvlo");
               EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cvlp");
               Eq  : Unbounded_String;
               Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "cvln");
               OutI : constant String := Pir_Emit.Next_Reg (Ctx.E, "cvlr");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & Pir_Emit.Img (Elem_Sz));
               Pir_Emit.Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & Ref_P & ", " & Off);
               Eq := To_Unbounded_String (Emit_Elem_Eq (EP, Term_V, ETI, Elem_Sz));
               Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "br " & To_String (Eq) & ", " & Dn & "(" & Idx & "), " & Lp & "(" & Nxt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn, OutI & ": i64");
               return OutI;
            end Emit_Virt_Len;
         begin
            if Subp_Low = """+""" then
               Handled := True;
               declare
                  LV     : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV     : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  L_Ptr  : constant Boolean := Is_Access (LV.Ada_Type);
                  PV     : constant Expr_Val := (if L_Ptr then LV else RV);
                  OV     : constant Expr_Val := (if L_Ptr then RV else LV);
                  Elem_T : constant Node_Id := Elem_Type_From_Ptr (PV.Ada_Type);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  ESz    : constant Natural := Natural'Max (1, Elem_Storage_Size (ETI));
                  O64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (OV.Reg), To_String (OV.Pir_Type), False);
                  BOff   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpbo");
                  NP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpp");
               begin
                  Emit_Ptr_Null_Check (To_String (PV.Reg));
                  Pir_Emit.Emit_Inst (Ctx.E, BOff & " = mul.i64 " & O64 & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, NP   & " = ptr_add.i64 " & To_String (PV.Reg) & ", " & BOff);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (NP);
                  return Res;
               end;
            elsif Subp_Low = """-""" then
               Handled := True;
               declare
                  LV     : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV     : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  Elem_T : constant Node_Id := Elem_Type_From_Ptr (LV.Ada_Type);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  ESz    : constant Natural := Natural'Max (1, Elem_Storage_Size (ETI));
               begin
                  Emit_Ptr_Null_Check (To_String (LV.Reg));
                  if Is_Access (RV.Ada_Type) then
                     declare
                        LI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpli");
                        RI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpri");
                        Df  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpdf");
                        Qt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpqt");
                        RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
                        PT  : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i64");
                     begin
                        Emit_Ptr_Null_Check (To_String (RV.Reg));
                        Pir_Emit.Emit_Inst (Ctx.E, LI & " = ptrtoint.i64 " & To_String (LV.Reg));
                        Pir_Emit.Emit_Inst (Ctx.E, RI & " = ptrtoint.i64 " & To_String (RV.Reg));
                        Pir_Emit.Emit_Inst (Ctx.E, Df & " = sub.i64 " & LI & ", " & RI);
                        Pir_Emit.Emit_Inst (Ctx.E, Qt & " = div_s.i64 " & Df & ", " & Pir_Emit.Img (ESz));
                        Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String (PT); Res.Align := 8;
                        Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, Qt, "i64", PT, False));
                        return Res;
                     end;
                  else
                     declare
                        O64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (RV.Reg), To_String (RV.Pir_Type), False);
                        NegO : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpno");
                        BOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpbo");
                        NP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpp");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, NegO & " = sub.i64 0, " & O64);
                        Pir_Emit.Emit_Inst (Ctx.E, BOff & " = mul.i64 " & NegO & ", " & Pir_Emit.Img (ESz));
                        Pir_Emit.Emit_Inst (Ctx.E, NP   & " = ptr_add.i64 " & To_String (LV.Reg) & ", " & BOff);
                        Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
                        Res.Reg := To_Unbounded_String (NP);
                        return Res;
                     end;
                  end if;
               end;
            elsif Subp_Low = "increment" or else Subp_Low = "decrement" then
               Handled := True;
               declare
                  RL     : constant Expr_Val := Emit_LValue (Ctx, Effective_Actual (Formals.Element (1)));
                  Elem_T : constant Node_Id := Elem_Type_From_Ptr (RL.Ada_Type);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  ESz    : constant Integer := (if Subp_Low = "increment" then Natural'Max (1, Elem_Storage_Size (ETI))
                                                else -Natural'Max (1, Elem_Storage_Size (ETI)));
                  CurP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpid");
                  NewP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpnp");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, CurP & " = load.ptr " & To_String (RL.Reg) & ", align 8");
                  Emit_Ptr_Null_Check (CurP);
                  Pir_Emit.Emit_Inst (Ctx.E, NewP & " = ptr_add.i64 " & CurP & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & NewP & ", " & To_String (RL.Reg) & ", align 8");
                  return Res;
               end;
            elsif Subp_Low = "virtual_length" then
               Handled := True;
               declare
                  RV     : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "ref"));
                  TE     : constant Node_Id := Formal_By_Name (Formals, "terminator");
                  Elem_T : constant Node_Id := Elem_Type_From_Ptr (RV.Ada_Type);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  ESz    : constant Natural := Natural'Max (1, Elem_Storage_Size (ETI));
                  TV     : constant Expr_Val := Emit_Expr (Ctx, TE, Elem_T);
                  Len64  : Unbounded_String;
                  RTI    : constant Type_Info := Get_Type_Info (Ctx, Ret_T);
                  PT     : constant String := (if Length (RTI.Pir_Type) > 0 then To_String (RTI.Pir_Type) else "i64");
               begin
                  Emit_Deref_Null_Check (To_String (RV.Reg));
                  Len64 := To_Unbounded_String (Emit_Virt_Len (To_String (RV.Reg), TV, ETI, ESz));
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String (PT); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Len64), "i64", PT, False));
                  return Res;
               end;
            elsif Subp_Low = "value" then
               Handled := True;
               declare
                  RV     : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "ref"));
                  LE     : constant Node_Id := Formal_By_Name (Formals, "length");
                  TE     : constant Node_Id := Formal_By_Name (Formals, "terminator");
                  Elem_T : constant Node_Id := Elem_Type_From_Ptr (RV.Ada_Type);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  ESz    : constant Natural := Natural'Max (1, Elem_Storage_Size (ETI));
                  EAl    : constant Positive := Natural'Max (1, Elem_Storage_Align (ETI));
                  Cnt64  : Unbounded_String;
                  TotB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpvb");
                  ASz    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpvs");
                  Buf    : Unbounded_String;
                  Idx_T  : constant Node_Id := Array_Index_Type (Ret_T, 1);
                  BTy, LoR, HiR : Unbounded_String;
                  F64    : Unbounded_String;
                  AddL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpva");
                  L64    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpvl");
                  HasB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpvh");
                  DoCp   : constant String := Pir_Emit.Next_Label (Ctx.E, "cpv_c");
                  DnCp   : constant String := Pir_Emit.Next_Label (Ctx.E, "cpv_d");
               begin
                  Emit_Deref_Null_Check (To_String (RV.Reg));
                  if Node_Valid (LE) then
                     declare
                        LV : constant Expr_Val := Emit_Expr (Ctx, LE);
                     begin
                        Cnt64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False));
                     end;
                  else
                     declare
                        TV  : constant Expr_Val := Emit_Expr (Ctx, TE, Elem_T);
                        VL  : constant String := Emit_Virt_Len (To_String (RV.Reg), TV, ETI, ESz);
                        P1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpvp1");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, P1 & " = add.i64 " & VL & ", 1");
                        Cnt64 := To_Unbounded_String (P1);
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, TotB & " = mul.i64 " & To_String (Cnt64) & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, ASz  & " = max_s.i64 " & TotB & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", ASz & ", " & Pir_Emit.Img (EAl), "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, HasB & " = cmp_gt_s.i64 " & TotB & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & HasB & ", " & DoCp & ", " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DoCp);
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (RV.Reg) & ", " & TotB & ", align " & Pir_Emit.Img (EAl));
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DnCp);
                  if Node_Valid (Idx_T) then
                     Emit_Type_Bounds (Ctx, Idx_T, BTy, LoR, HiR);
                     F64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LoR), To_String (BTy), Get_Type_Info (Ctx, Idx_T).Is_Unsigned));
                  else
                     F64 := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "cpvf"));
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, AddL & " = add.i64 " & To_String (F64) & ", " & To_String (Cnt64));
                  Pir_Emit.Emit_Inst (Ctx.E, L64  & " = sub.i64 " & AddL & ", 1");
                  Res.Kind := EK_Slice;
                  Res.Reg := Buf;
                  Res.Ada_Type := Ret_T;
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Align := EAl;
                  Res.NDims := 1;
                  Res.First_Regs (1) := F64;
                  Res.Last_Regs (1)  := To_Unbounded_String (L64);
                  return Res;
               end;
            elsif Subp_Low = "copy_array" then
               Handled := True;
               declare
                  SV     : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  TV     : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "target"));
                  LV     : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "length"));
                  Elem_T : constant Node_Id := Elem_Type_From_Ptr (SV.Ada_Type);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  ESz    : constant Natural := Natural'Max (1, Elem_Storage_Size (ETI));
                  EAl    : constant Positive := Natural'Max (1, Elem_Storage_Align (ETI));
                  L64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False);
                  TotB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpab");
                  HasB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cpah");
                  DoCp   : constant String := Pir_Emit.Next_Label (Ctx.E, "cpa_c");
                  DnCp   : constant String := Pir_Emit.Next_Label (Ctx.E, "cpa_d");
               begin
                  Emit_Deref_Null_Check (To_String (SV.Reg));
                  Emit_Deref_Null_Check (To_String (TV.Reg));
                  Pir_Emit.Emit_Inst (Ctx.E, TotB & " = mul.i64 " & L64 & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, HasB & " = cmp_gt_s.i64 " & TotB & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & HasB & ", " & DoCp & ", " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DoCp);
                  Pir_Emit.Emit_Inst (Ctx.E, "memmove " & To_String (TV.Reg) & ", " & To_String (SV.Reg) & ", " & TotB & ", align " & Pir_Emit.Img (EAl));
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DnCp);
                  return Res;
               end;
            elsif Subp_Low = "copy_terminated_array" then
               Handled := True;
               declare
                  SV     : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  TV     : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "target"));
                  LimV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "limit"));
                  Elem_T : constant Node_Id := Elem_Type_From_Ptr (SV.Ada_Type);
                  ETI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  ESz    : constant Natural := Natural'Max (1, Elem_Storage_Size (ETI));
                  EAl    : constant Positive := Natural'Max (1, Elem_Storage_Align (ETI));
                  TermV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "terminator"), Elem_T);
                  Lim64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (LimV.Reg), To_String (LimV.Pir_Type), False);
                  SLp    : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_sl");
                  SBd    : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_sb");
                  SDn    : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_sd");
                  SIdx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctsi");
                  SCnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctsc");
                  SOff   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctso");
                  SEP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctsp");
                  SEq    : Unbounded_String;
                  SNxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctsn");
                  Cnt    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctcn");
                  TotB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cttb");
                  HasB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cthb");
                  DoCp   : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_c");
                  DnCp   : constant String := Pir_Emit.Next_Label (Ctx.E, "ct_d");
               begin
                  Emit_Deref_Null_Check (To_String (SV.Reg));
                  Emit_Deref_Null_Check (To_String (TV.Reg));
                  -- Scan up to Limit elements (inclusive of Terminator if found before Limit)
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & SLp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, SLp, SIdx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, SCnd & " = cmp_lt_s.i64 " & SIdx & ", " & Lim64);
                  Pir_Emit.Emit_Term (Ctx.E, "br " & SCnd & ", " & SBd & ", " & SDn & "(" & SIdx & ")");
                  Pir_Emit.Emit_Label (Ctx.E, SBd);
                  Pir_Emit.Emit_Inst (Ctx.E, SOff & " = mul.i64 " & SIdx & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, SEP  & " = ptr_add.i64 " & To_String (SV.Reg) & ", " & SOff);
                  SEq := To_Unbounded_String (Emit_Elem_Eq (SEP, TermV, ETI, ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, SNxt & " = add.i64 " & SIdx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & To_String (SEq) & ", " & SDn & "(" & SNxt & "), " & SLp & "(" & SNxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, SDn, Cnt & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, TotB & " = mul.i64 " & Cnt & ", " & Pir_Emit.Img (ESz));
                  Pir_Emit.Emit_Inst (Ctx.E, HasB & " = cmp_gt_s.i64 " & TotB & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & HasB & ", " & DoCp & ", " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DoCp);
                  Pir_Emit.Emit_Inst (Ctx.E, "memmove " & To_String (TV.Reg) & ", " & To_String (SV.Reg) & ", " & TotB & ", align " & Pir_Emit.Img (EAl));
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnCp);
                  Pir_Emit.Emit_Label (Ctx.E, DnCp);
                  return Res;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 5. Ada.Text_IO & Text_IO & Ada.Wide_Text_IO & Generic I/O Subpackages
      -- =====================================================================
      if Pkg_Path = "ada.text_io" or else Pkg_Path = "text_io" or else Pkg_Path = "ada.wide_text_io" then
         declare
            Is_Wide_IO : constant Boolean := (Pkg_Path = "ada.wide_text_io");
            Dummy      : Unbounded_String;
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
                  elsif Is_Wide_IO then
                     declare
                        SP  : Unbounded_String;
                        SL  : Unbounded_String;
                        Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "wp_lp");
                        Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "wp_bd");
                        Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "wp_dn");
                        Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "wpi");
                        Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "wpc");
                        C16 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wpv");
                        C32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wp3");
                        Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "wpn");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                        Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                        Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                        Pir_Emit.Emit_Label (Ctx.E, Bd);
                        declare
                           CP : constant String := Emit_Char_Ptr (Ctx, To_String (SP), Idx, True);
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, C16 & " = load.i16 " & CP & ", align 2");
                        end;
                        Pir_Emit.Emit_Inst (Ctx.E, C32 & " = zext.i32 " & C16);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_char", F_Reg & ", " & C32, "void", Dummy);
                        Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                        Pir_Emit.Emit_Label (Ctx.E, Dn);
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
                  if Is_Wide_IO then
                     declare
                        Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "wpl_lp");
                        Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "wpl_bd");
                        Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "wpl_dn");
                        Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "wpli");
                        Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "wplc");
                        C16 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wplv");
                        C32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wpl3");
                        Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "wpln");
                     begin
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                        Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                        Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (SL));
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                        Pir_Emit.Emit_Label (Ctx.E, Bd);
                        declare
                           CP : constant String := Emit_Char_Ptr (Ctx, To_String (SP), Idx, True);
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, C16 & " = load.i16 " & CP & ", align 2");
                        end;
                        Pir_Emit.Emit_Inst (Ctx.E, C32 & " = zext.i32 " & C16);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_char", F_Reg & ", " & C32, "void", Dummy);
                        Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                        Pir_Emit.Emit_Label (Ctx.E, Dn);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_new_line", F_Reg & ", 1", "void", Dummy);
                     end;
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_line", F_Reg & ", " & To_String (SP) & ", " & To_String (SL), "void", Dummy);
                  end if;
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
                        if Is_Wide_IO then
                           declare
                              C16 : constant String := Pir_Emit.Next_Reg (Ctx.E, "gw");
                              WP  : constant String := Emit_Char_Ptr (Ctx, To_String (SP), Idx, True);
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, C16 & " = trunc.i16 " & To_String (C32));
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & C16 & ", " & WP & ", align 2");
                           end;
                        else
                           Pir_Emit.Emit_Inst (Ctx.E, C8  & " = trunc.i8 " & To_String (C32));
                           Pir_Emit.Emit_Inst (Ctx.E, CP  & " = ptr_add.i64 " & To_String (SP) & ", " & Idx);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & C8 & ", " & CP & ", align 1");
                        end if;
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
                     ML  : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
                     Adj : constant String := Pir_Emit.Next_Reg (Ctx.E, "gl_a");
                     Lst : constant String := Pir_Emit.Next_Reg (Ctx.E, "gl_l");
                     LTI : constant Type_Info := Get_Type_Info (Ctx, LLV.Ada_Type);
                  begin
                     if Is_Wide_IO then
                        declare
                           TmpB : Unbounded_String;
                           ASz  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wglas");
                           Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "wgl_lp");
                           Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "wgl_bd");
                           Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "wgl_dn");
                           Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wgli");
                           Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wglc");
                           BP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wglbp");
                           B8   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wglb8");
                           C16  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wgl16");
                           Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wgln");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & ML & ", 1");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", ASz & ", 1", "ptr", TmpB, Nounwind => True);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_line", F_Reg & ", " & To_String (TmpB) & ", " & ML, "i64", NRead);
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                           Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                           Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & To_String (NRead));
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                           Pir_Emit.Emit_Label (Ctx.E, Bd);
                           Pir_Emit.Emit_Inst (Ctx.E, BP  & " = ptr_add.i64 " & To_String (TmpB) & ", " & Idx);
                           Pir_Emit.Emit_Inst (Ctx.E, B8  & " = load.i8 " & BP & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, C16 & " = zext.i16 " & B8);
                           declare
                              WP : constant String := Emit_Char_Ptr (Ctx, To_String (ILV.Reg), Idx, True);
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & C16 & ", " & WP & ", align 2");
                           end;
                           Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                           Pir_Emit.Emit_Label (Ctx.E, Dn);
                        end;
                     else
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_line", F_Reg & ", " & To_String (ILV.Reg) & ", " & ML, "i64", NRead);
                     end if;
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

            elsif Subp_Low = "end_of_line" or else Subp_Low = "end_of_page" or else Subp_Low = "end_of_file" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (True);
                  Fn    : constant String :=
                    (if Subp_Low = "end_of_line" then "@__ada_tio_eol"
                     elsif Subp_Low = "end_of_page" then "@__ada_tio_end_of_page"
                     else "@__ada_tio_eof");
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
                  FE     : constant Node_Id := Formal_By_Name (Formals, "file");
                  ME     : constant Node_Id := Formal_By_Name (Formals, "mode");
                  NE     : constant Node_Id := Formal_By_Name (Formals, "name");
                  FLV    : constant Expr_Val := Emit_LValue (Ctx, FE);
                  Old_FH : constant String := Pir_Emit.Next_Reg (Ctx.E, "ofh");
                  MV     : constant Expr_Val := (if Node_Valid (ME) then Emit_Expr (Ctx, ME) else (others => <>));
                  M32    : constant String :=
                    (if Node_Valid (ME) then Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", True)
                     else Emit_Int_Const (Ctx, 1, "i32", "md"));
                  NP     : Unbounded_String := To_Unbounded_String ("null");
                  NL32   : Unbounded_String := To_Unbounded_String ("0");
                  Fn     : constant String := (if Subp_Low = "create" then "@__ada_tio_create" else "@__ada_tio_open");
                  FH     : Unbounded_String;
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
                  Pir_Emit.Emit_Inst (Ctx.E, Old_FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_io_check_not_open", Old_FH, "void", Dummy);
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
                  Is_Acc : constant Boolean := Node_Valid (Ret_T) and then Is_Access (Ret_T);
                  Base_Fn : constant String :=
                    (if Subp_Low = "standard_input" then "@__ada_tio_std_in"
                     elsif Subp_Low = "standard_output" then "@__ada_tio_std_out"
                     elsif Subp_Low = "standard_error" then "@__ada_tio_std_err"
                     elsif Subp_Low = "current_input" then "@__ada_tio_cur_in"
                     elsif Subp_Low = "current_output" then "@__ada_tio_cur_out"
                     else "@__ada_tio_cur_err");
                  Fn : constant String := (if Is_Acc then Base_Fn & "_acc" else Base_Fn);
                  PT : constant String := (if Is_Acc then "ptr" else "i64");
                  FH : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, "", PT, FH, Nounwind => True);
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := Ret_T;
                  Res.Pir_Type := To_Unbounded_String (PT);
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

            elsif Subp_Low = "set_line_length" or else Subp_Low = "set_page_length"
              or else Subp_Low = "set_col" or else Subp_Low = "set_line"
            then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  TV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "to"));
                  T64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), False);
                  Fn    : constant String :=
                    (if Subp_Low = "set_line_length" then "@__ada_tio_set_line_length"
                     elsif Subp_Low = "set_page_length" then "@__ada_tio_set_page_length"
                     elsif Subp_Low = "set_col" then "@__ada_tio_set_col"
                     else "@__ada_tio_set_line");
               begin
                  Emit_Call_Or_Invoke (Ctx, Fn, F_Reg & ", " & T64, "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "line_length" or else Subp_Low = "page_length"
              or else Subp_Low = "col" or else Subp_Low = "line" or else Subp_Low = "page"
            then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
                  Fn    : constant String :=
                    (if Subp_Low = "line_length" then "@__ada_tio_line_length"
                     elsif Subp_Low = "page_length" then "@__ada_tio_page_length"
                     elsif Subp_Low = "col" then "@__ada_tio_col"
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

            elsif Subp_Low = "new_page" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (False);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_new_page", F_Reg, "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "skip_page" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (True);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_skip_page", F_Reg, "void", Dummy);
                  return Res;
               end;

            elsif Subp_Low = "look_ahead" then
               Handled := True;
               declare
                  F_Reg   : constant String := Eval_File_Or_Default (True);
                  ILV     : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "item"));
                  ELV     : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "end_of_line"));
                  LTI     : constant Type_Info := Get_Type_Info (Ctx, ILV.Ada_Type);
                  Eol_Tmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "lae");
                  C32     : Unbounded_String;
                  E32     : constant String := Pir_Emit.Next_Reg (Ctx.E, "laev");
                  EB      : constant String := Pir_Emit.Next_Reg (Ctx.E, "laeb");
               begin
                  Pir_Emit.Emit_Entry_Alloca (Ctx.E, Eol_Tmp & " = alloca i32, align 4");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_look_ahead", F_Reg & ", " & Eol_Tmp, "i32", C32);
                  declare
                     Ch : constant String := Emit_Int_Convert (Ctx, To_String (C32), "i32", To_String (LTI.Pir_Type), True);
                  begin
                     Pir_Emit.Emit_Inst
                       (Ctx.E, "store." & To_String (LTI.Pir_Type) & " " & Ch
                        & ", " & To_String (ILV.Reg) & ", align " & Pir_Emit.Img (LTI.Align));
                  end;
                  Pir_Emit.Emit_Inst (Ctx.E, E32 & " = load.i32 " & Eol_Tmp & ", align 4");
                  Pir_Emit.Emit_Inst (Ctx.E, EB & " = cmp_ne.i32 " & E32 & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & EB & ", " & To_String (ELV.Reg) & ", align 1");
                  return Res;
               end;

            elsif Subp_Low = "get_immediate" then
               Handled := True;
               declare
                  F_Reg : constant String := Eval_File_Or_Default (True);
                  ILV   : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "item"));
                  AE    : constant Node_Id := Formal_By_Name (Formals, "available");
                  LTI   : constant Type_Info := Get_Type_Info (Ctx, ILV.Ada_Type);
                  C32   : Unbounded_String;
               begin
                  if Node_Valid (AE) then
                     declare
                        ALV    : constant Expr_Val := Emit_LValue (Ctx, AE);
                        Av_Tmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "gia");
                        A32    : constant String := Pir_Emit.Next_Reg (Ctx.E, "giav");
                        AB     : constant String := Pir_Emit.Next_Reg (Ctx.E, "giab");
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, Av_Tmp & " = alloca i32, align 4");
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_immediate_avail", F_Reg & ", " & Av_Tmp, "i32", C32);
                        Pir_Emit.Emit_Inst (Ctx.E, A32 & " = load.i32 " & Av_Tmp & ", align 4");
                        Pir_Emit.Emit_Inst (Ctx.E, AB & " = cmp_ne.i32 " & A32 & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & AB & ", " & To_String (ALV.Reg) & ", align 1");
                     end;
                  else
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_immediate", F_Reg, "i32", C32);
                  end if;
                  declare
                     Ch : constant String := Emit_Int_Convert (Ctx, To_String (C32), "i32", To_String (LTI.Pir_Type), True);
                  begin
                     Pir_Emit.Emit_Inst
                       (Ctx.E, "store." & To_String (LTI.Pir_Type) & " " & Ch
                        & ", " & To_String (ILV.Reg) & ", align " & Pir_Emit.Img (LTI.Align));
                  end;
                  return Res;
               end;
            end if;
         end;
      end if;

      -- Ada.Text_IO / Ada.Wide_Text_IO generic I/O subpackages
      if Pkg_Path = "ada.text_io.integer_io" or else Pkg_Path = "ada.integer_text_io"
        or else Pkg_Path = "ada.wide_text_io.integer_io" or else Pkg_Path = "ada.integer_wide_text_io"
        or else Pkg_Path = "ada.text_io.modular_io" or else Pkg_Path = "ada.wide_text_io.modular_io"
        or else Pkg_Path = "ada.text_io.float_io" or else Pkg_Path = "ada.float_text_io"
        or else Pkg_Path = "ada.wide_text_io.float_io" or else Pkg_Path = "ada.float_wide_text_io"
        or else Pkg_Path = "ada.text_io.fixed_io" or else Pkg_Path = "ada.text_io.decimal_io"
        or else Pkg_Path = "ada.wide_text_io.fixed_io" or else Pkg_Path = "ada.wide_text_io.decimal_io"
        or else Pkg_Path = "ada.text_io.enumeration_io" or else Pkg_Path = "ada.wide_text_io.enumeration_io"
      then
         declare
            Is_Mod  : constant Boolean := (Pkg_Path = "ada.text_io.modular_io" or else Pkg_Path = "ada.wide_text_io.modular_io");
            Is_Fix  : constant Boolean :=
              (Pkg_Path = "ada.text_io.fixed_io" or else Pkg_Path = "ada.text_io.decimal_io"
               or else Pkg_Path = "ada.wide_text_io.fixed_io" or else Pkg_Path = "ada.wide_text_io.decimal_io");
            Is_Flt  : constant Boolean :=
              (Pkg_Path = "ada.text_io.float_io" or else Pkg_Path = "ada.float_text_io"
               or else Pkg_Path = "ada.wide_text_io.float_io" or else Pkg_Path = "ada.float_wide_text_io"
               or else Is_Fix);
            Is_Enum : constant Boolean := (Pkg_Path = "ada.text_io.enumeration_io" or else Pkg_Path = "ada.wide_text_io.enumeration_io");
            Num_T   : constant Node_Id := Get_Generic_Actual_Type (Subp_Decl, 1);
            Dummy   : Unbounded_String;

            -- Resolve an optional Text_IO formal (Width/Base/Fore/Aft/Exp/Set):
            -- prefer explicit actual, otherwise evaluate the instantiated package's
            -- Default_* variable (except for uncompiled RTL pre-instantiations such as
            -- Ada.Integer_Text_IO / Ada.Float_Text_IO).
            function IO_Param_Expr (Name_Low : String) return Node_Id is
               Exp_E : constant Node_Id := Explicit_Formal_By_Name (Formals, Name_Low);
               Def_E : constant Node_Id := Formal_By_Name (Formals, Name_Low);
            begin
               if Node_Valid (Exp_E) then
                  return Exp_E;
               end if;
               if Node_Valid (Def_E) and then Unit_Valid (Get_Node (Subp_Decl).Unit) then
                  declare
                     UName : constant String :=
                       To_Lower (To_String (Get_Unit (Get_Node (Subp_Decl).Unit).Full_Name));
                  begin
                     if UName /= "ada.integer_text_io"
                       and then UName /= "ada.float_text_io"
                       and then UName /= "ada.integer_wide_text_io"
                       and then UName /= "ada.float_wide_text_io"
                       and then UName /= "ada.text_io"
                       and then UName /= "ada.wide_text_io"
                     then
                        return Def_E;
                     end if;
                  end;
               end if;
               return Nil_Node_Id;
            end IO_Param_Expr;

            function IO_Formal_Type (Name_Low : String) return Node_Id is
            begin
               for K in 1 .. Natural (Formals.Length) loop
                  declare
                     FP : constant Formal_Param := Formals.Element (K);
                  begin
                     if Node_Valid (FP.Def_Name)
                       and then To_Lower (Name_Text (Get_Node (FP.Def_Name).Name)) = Name_Low
                     then
                        return FP.Param_Type;
                     end if;
                  end;
               end loop;
               return Nil_Node_Id;
            end IO_Formal_Type;

            function Eval_IO_Int_Param
              (Name_Low    : String;
               Default_Str : String;
               Min_Val     : Integer := 0;
               Max_Val     : Integer := Integer'Last) return String
            is
               PE : constant Node_Id := IO_Param_Expr (Name_Low);
               PT : constant Node_Id := IO_Formal_Type (Name_Low);
            begin
               if Node_Valid (PE) then
                  declare
                     PV  : constant Expr_Val := Emit_Expr (Ctx, PE, PT);
                     P32 : constant String :=
                       Emit_Int_Convert (Ctx, To_String (PV.Reg), To_String (PV.Pir_Type), "i32", False);
                  begin
                     if Node_Valid (PT) then
                        Emit_Range_Check (Ctx, To_String (PV.Reg), To_String (PV.Pir_Type), PT);
                     else
                        declare
                           LoC : constant String := Pir_Emit.Next_Reg (Ctx.E, "iolo");
                           HiC : constant String := Pir_Emit.Next_Reg (Ctx.E, "iohi");
                           Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "iobd");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, LoC & " = cmp_lt_s.i32 " & P32 & ", " & Pir_Emit.Img (Min_Val));
                           Pir_Emit.Emit_Inst (Ctx.E, HiC & " = cmp_gt_s.i32 " & P32 & ", " & Pir_Emit.Img (Max_Val));
                           Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & LoC & ", " & HiC);
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     end if;
                     return P32;
                  end;
               end if;
               return Default_Str;
            end Eval_IO_Int_Param;

            -- Case-insensitive (identifiers) / case-sensitive (char literals) lookup
            -- in the enum image table, raising Data_Error (not Constraint_Error!) on miss.
            procedure Emit_Enum_Lookup_Data_Error
              (Buf_Ptr : String;
               Len64   : String;
               Tbl_Sym : String;
               Cnt     : Natural;
               Out_Pos : out Unbounded_String)
            is
               EmptyC : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_em");
               B0     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_b0");
               IsQ0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_q0");
               IsL3   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_l3");
               P2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_p2");
               B2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_b2");
               IsQ2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_q2");
               Q01    : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_q1");
               IsCL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_cl");
               ChkQ2L : constant String := Pir_Emit.Next_Label (Ctx.E, "el_cq2");
               EndQ2L : constant String := Pir_Emit.Next_Label (Ctx.E, "el_eq2");
               TA     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_ta");
               KLp    : constant String := Pir_Emit.Next_Label (Ctx.E, "el_klp");
               KBd    : constant String := Pir_Emit.Next_Label (Ctx.E, "el_kbd");
               KNx    : constant String := Pir_Emit.Next_Label (Ctx.E, "el_knx");
               JLp    : constant String := Pir_Emit.Next_Label (Ctx.E, "el_jlp");
               JBd    : constant String := Pir_Emit.Next_Label (Ctx.E, "el_jbd");
               MissL  : constant String := Pir_Emit.Next_Label (Ctx.E, "el_ms");
               FoundL : constant String := Pir_Emit.Next_Label (Ctx.E, "el_fd");
               KIdx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_k");
               KCnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_kc");
               EP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_ep");
               ES     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_es");
               EL32   : Unbounded_String;
               EqL    : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_eql");
               JIdx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_j");
               JCnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_jc");
               P1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_p1");
               C1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_c1");
               PE     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_pe");
               C2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_c2");
               Lo1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_lo1");
               Lo2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_lo2");
               IsLo   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_il");
               NotCL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_nc");
               DoUp   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_du");
               UpC1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_up");
               Eff1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_e1");
               ChEq   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_eq");
               JNxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_jn");
               KNxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_kn");
               FPos64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_fp");
               FPos32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "el_f3");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, EmptyC & " = cmp_le_s.i64 " & Len64 & ", 0");
               Emit_Check_Fail_If (Ctx, EmptyC, "@__ada_exc_data_error");
               Pir_Emit.Emit_Inst (Ctx.E, B0 & " = load.i8 " & Buf_Ptr & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, IsQ0 & " = cmp_eq.i8 " & B0 & ", 39");
               Pir_Emit.Emit_Inst (Ctx.E, IsL3 & " = cmp_eq.i64 " & Len64 & ", 3");
               Pir_Emit.Emit_Inst (Ctx.E, Q01 & " = and.i8 " & IsQ0 & ", " & IsL3);
               Pir_Emit.Emit_Term (Ctx.E, "br " & Q01 & ", " & ChkQ2L & ", " & EndQ2L & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, ChkQ2L);
               Pir_Emit.Emit_Inst (Ctx.E, P2 & " = ptr_add.i64 " & Buf_Ptr & ", 2");
               Pir_Emit.Emit_Inst (Ctx.E, B2 & " = load.i8 " & P2 & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, IsQ2 & " = cmp_eq.i8 " & B2 & ", 39");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & EndQ2L & "(" & IsQ2 & ")");
               Pir_Emit.Emit_Label (Ctx.E, EndQ2L, IsCL & ": i8");
               Pir_Emit.Emit_Inst (Ctx.E, NotCL & " = xor.i8 " & IsCL & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, TA & " = addr " & Tbl_Sym);
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & KLp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, KLp, KIdx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, KCnd & " = cmp_lt_s.i64 " & KIdx & ", " & Pir_Emit.Img (Cnt));
               Pir_Emit.Emit_Term (Ctx.E, "br " & KCnd & ", " & KBd & ", " & MissL);
               Pir_Emit.Emit_Label (Ctx.E, KBd);
               Pir_Emit.Emit_Inst (Ctx.E, EP & " = elem_ptr ptr, " & TA & ", " & KIdx);
               Pir_Emit.Emit_Inst (Ctx.E, ES & " = load.ptr " & EP & ", align 8");
               Emit_Call_Or_Invoke (Ctx, "@__ada_cstr_len", ES, "i32", EL32, Nounwind => True);
               declare
                  EL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (EL32), "i32", False);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, EqL & " = cmp_eq.i64 " & EL64 & ", " & Len64);
               end;
               Pir_Emit.Emit_Term (Ctx.E, "br " & EqL & ", " & JLp & "(0), " & KNx);
               Pir_Emit.Emit_Label (Ctx.E, JLp, JIdx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, JCnd & " = cmp_lt_s.i64 " & JIdx & ", " & Len64);
               Pir_Emit.Emit_Term (Ctx.E, "br " & JCnd & ", " & JBd & ", " & FoundL & "(" & KIdx & ")");
               Pir_Emit.Emit_Label (Ctx.E, JBd);
               Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & Buf_Ptr & ", " & JIdx);
               Pir_Emit.Emit_Inst (Ctx.E, C1 & " = load.i8 " & P1 & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, PE & " = ptr_add.i64 " & ES & ", " & JIdx);
               Pir_Emit.Emit_Inst (Ctx.E, C2 & " = load.i8 " & PE & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, Lo1 & " = cmp_ge_u.i8 " & C1 & ", 97");
               Pir_Emit.Emit_Inst (Ctx.E, Lo2 & " = cmp_le_u.i8 " & C1 & ", 122");
               Pir_Emit.Emit_Inst (Ctx.E, IsLo & " = and.i8 " & Lo1 & ", " & Lo2);
               Pir_Emit.Emit_Inst (Ctx.E, DoUp & " = and.i8 " & NotCL & ", " & IsLo);
               Pir_Emit.Emit_Inst (Ctx.E, UpC1 & " = sub.i8 " & C1 & ", 32");
               Pir_Emit.Emit_Inst (Ctx.E, Eff1 & " = select.i8 " & DoUp & ", " & UpC1 & ", " & C1);
               Pir_Emit.Emit_Inst (Ctx.E, ChEq & " = cmp_eq.i8 " & Eff1 & ", " & C2);
               Pir_Emit.Emit_Inst (Ctx.E, JNxt & " = add.i64 " & JIdx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "br " & ChEq & ", " & JLp & "(" & JNxt & "), " & KNx);
               Pir_Emit.Emit_Label (Ctx.E, KNx);
               Pir_Emit.Emit_Inst (Ctx.E, KNxt & " = add.i64 " & KIdx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & KLp & "(" & KNxt & ")");
               Pir_Emit.Emit_Label (Ctx.E, MissL);
               Emit_Raise_Tag (Ctx, "@__ada_exc_data_error");
               Pir_Emit.Emit_Label (Ctx.E, FoundL, FPos64 & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, FPos32 & " = trunc.i32 " & FPos64);
               Out_Pos := To_Unbounded_String (FPos32);
            end Emit_Enum_Lookup_Data_Error;
         begin
            if Subp_Low = "put" then
               Handled := True;
               declare
                  To_E  : constant Node_Id := Formal_By_Name (Formals, "to");
                  IE    : constant Node_Id := Formal_By_Name (Formals, "item");
                  IV    : constant Expr_Val := Emit_Expr (Ctx, IE, Num_T);
               begin
                  -- RM 6.4.1(13): Check Item against the instantiated subtype Num/Enum
                  -- BEFORE checking file status or performing I/O!
                  if Node_Valid (Num_T) then
                     Emit_Range_Check (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), Num_T);
                  end if;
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
                                 A32 : constant String := Eval_IO_Int_Param ("aft", (if Is_Fix then "2" else "5"));
                                 E32 : constant String := Eval_IO_Int_Param ("exp", (if Is_Fix then "0" else "3"));
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_float_str", To_String (TP) & ", " & TL32 & ", " & F64 & ", " & A32 & ", " & E32, "void", Dummy);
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
                                 SE   : constant Node_Id := IO_Param_Expr ("set");
                                 IsLo : Unbounded_String := To_Unbounded_String ("0");
                              begin
                                 if Node_Valid (SE) then
                                    declare
                                       SV  : constant Expr_Val := Emit_Expr (Ctx, SE);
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
                                    L64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (L32), "i32", False);
                                    Too  : constant String := Pir_Emit.Next_Reg (Ctx.E, "etoo");
                                    FCh  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efch");
                                    IsQ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efq");
                                    NotQ : constant String := Pir_Emit.Next_Reg (Ctx.E, "efnq");
                                    DoLo : constant String := Pir_Emit.Next_Reg (Ctx.E, "efdl");
                                    Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "ep_lp");
                                    Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "ep_bd");
                                    Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "ep_dn");
                                    Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epi");
                                    Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epc");
                                    SP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eps");
                                    Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "epb");
                                    G1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "epg1");
                                    G2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "epg2");
                                    IsU  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epu");
                                    Cvt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epcv");
                                    LoB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eplb");
                                    OutB : constant String := Pir_Emit.Next_Reg (Ctx.E, "epob");
                                    DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "epd");
                                    Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epn");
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
                                 B32    : constant String := Eval_IO_Int_Param ("base", "10", 2, 16);
                                 Is_Uns : constant Boolean :=
                                   Is_Mod or else (Node_Valid (IV.Ada_Type) and then Get_Type_Info (Ctx, IV.Ada_Type).Is_Unsigned);
                                 V64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), Is_Uns);
                                 Fn     : constant String := (if Is_Uns then "@__ada_tio_put_uint_str" else "@__ada_tio_put_int_str");
                              begin
                                 Emit_Call_Or_Invoke (Ctx, Fn, To_String (TP) & ", " & TL32 & ", " & V64 & ", " & B32, "void", Dummy);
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
                           F32 : constant String := Eval_IO_Int_Param ("fore", "2");
                           A32 : constant String := Eval_IO_Int_Param ("aft", (if Is_Fix then "2" else "5"));
                           E32 : constant String := Eval_IO_Int_Param ("exp", (if Is_Fix then "0" else "3"));
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_float", F_Reg & ", " & F64 & ", " & F32 & ", " & A32 & ", " & E32, "void", Dummy);
                        end;
                     elsif Is_Enum then
                        declare
                           Cnt  : Natural := 0;
                           Tbl  : constant String := Ensure_Enum_Image_Table (Ctx, IV.Ada_Type, Cnt);
                           PosR : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), IV.Ada_Type);
                           P64  : constant String := Emit_Widen_To_I64 (Ctx, PosR, To_String (IV.Pir_Type), True);
                           W32  : constant String := Eval_IO_Int_Param ("width", "0");
                           W64  : constant String := Emit_Widen_To_I64 (Ctx, W32, "i32", False);
                           SE   : constant Node_Id := IO_Param_Expr ("set");
                           IsLo : Unbounded_String := To_Unbounded_String ("0");
                           TA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "et");
                           EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ep");
                           CS   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ecs");
                           L32  : Unbounded_String;
                        begin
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
                              L64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (L32), "i32", False);
                              TotL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eftl");
                              LL64   : Unbounded_String;
                              HasLL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "efhl");
                              LLChk  : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_ll");
                              LLDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_ld");
                              TooW   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eftw");
                              Col64  : Unbounded_String;
                              SumC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efsc");
                              EndC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efec");
                              NeedNL : constant String := Pir_Emit.Next_Reg (Ctx.E, "efnl");
                              DoNLL  : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_nl");
                              Buf    : Unbounded_String;
                              FCh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "efch");
                              IsQ    : constant String := Pir_Emit.Next_Reg (Ctx.E, "efq");
                              NotQ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efnq");
                              DoLo   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efdl");
                              Lp     : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_lp");
                              Bd     : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_bd");
                              Dn     : constant String := Pir_Emit.Next_Label (Ctx.E, "ef_dn");
                              Idx    : constant String := Pir_Emit.Next_Reg (Ctx.E, "efi");
                              Cnd    : constant String := Pir_Emit.Next_Reg (Ctx.E, "efc");
                              SP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "efs");
                              Ch     : constant String := Pir_Emit.Next_Reg (Ctx.E, "efb");
                              G1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "efg1");
                              G2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "efg2");
                              IsU    : constant String := Pir_Emit.Next_Reg (Ctx.E, "efu");
                              Cvt    : constant String := Pir_Emit.Next_Reg (Ctx.E, "efcv");
                              LoB    : constant String := Pir_Emit.Next_Reg (Ctx.E, "eflb");
                              OutB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "efob");
                              DP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "efd");
                              Nxt    : constant String := Pir_Emit.Next_Reg (Ctx.E, "efn");
                           begin
                              -- RM A.10.10(11): Atomic Line_Length check (Layout_Error or New_Line)
                              Pir_Emit.Emit_Inst (Ctx.E, TotL & " = max_s.i64 " & L64 & ", " & W64);
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_line_length", F_Reg, "i64", LL64);
                              Pir_Emit.Emit_Inst (Ctx.E, HasLL & " = cmp_gt_s.i64 " & To_String (LL64) & ", 0");
                              Pir_Emit.Emit_Term (Ctx.E, "br " & HasLL & ", " & LLChk & ", " & LLDn);
                              Pir_Emit.Emit_Label (Ctx.E, LLChk);
                              Pir_Emit.Emit_Inst (Ctx.E, TooW & " = cmp_gt_s.i64 " & TotL & ", " & To_String (LL64));
                              Emit_Check_Fail_If (Ctx, TooW, "@__ada_exc_layout_error");
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_col", F_Reg, "i64", Col64);
                              Pir_Emit.Emit_Inst (Ctx.E, SumC & " = add.i64 " & To_String (Col64) & ", " & TotL);
                              Pir_Emit.Emit_Inst (Ctx.E, EndC & " = sub.i64 " & SumC & ", 1");
                              Pir_Emit.Emit_Inst (Ctx.E, NeedNL & " = cmp_gt_s.i64 " & EndC & ", " & To_String (LL64));
                              Pir_Emit.Emit_Term (Ctx.E, "br " & NeedNL & ", " & DoNLL & ", " & LLDn);
                              Pir_Emit.Emit_Label (Ctx.E, DoNLL);
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_new_line", F_Reg & ", 1", "void", Dummy);
                              Pir_Emit.Emit_Term (Ctx.E, "jmp " & LLDn);
                              Pir_Emit.Emit_Label (Ctx.E, LLDn);

                              Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", TotL & ", 1", "ptr", Buf, Nounwind => True);
                              Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (Buf) & ", 32, " & TotL & ", align 1");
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
                              Emit_Call_Or_Invoke (Ctx, "@__ada_tio_put_str", F_Reg & ", " & To_String (Buf) & ", " & TotL, "void", Dummy);
                           end;
                        end;
                     else
                        declare
                           W32    : constant String := Eval_IO_Int_Param ("width", "11");
                           B32    : constant String := Eval_IO_Int_Param ("base", "10", 2, 16);
                           Is_Uns : constant Boolean :=
                             Is_Mod or else (Node_Valid (IV.Ada_Type) and then Get_Type_Info (Ctx, IV.Ada_Type).Is_Unsigned);
                           V64    : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), Is_Uns);
                           Fn     : constant String := (if Is_Uns then "@__ada_tio_put_uint" else "@__ada_tio_put_int");
                        begin
                           Emit_Call_Or_Invoke (Ctx, Fn, F_Reg & ", " & V64 & ", " & W32 & ", " & B32, "void", Dummy);
                        end;
                     end if;
                  end;
                  return Res;
               end;

            elsif Subp_Low = "get" then
               Handled := True;
               declare
                  From_E    : constant Node_Id := Formal_By_Name (Formals, "from");
                  IE        : constant Node_Id := Formal_By_Name (Formals, "item");
                  LV        : constant Expr_Val := Emit_LValue (Ctx, IE);
                  LTI       : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                  Eff_Num_T : constant Node_Id := (if Node_Valid (Num_T) then Num_T else LV.Ada_Type);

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
                           Emit_IO_Range_Check_Data_Error (To_String (R64), "i64", Eff_Num_T);
                           if LV.Ada_Type /= Eff_Num_T then
                              Emit_Range_Check (Ctx, To_String (R64), "i64", LV.Ada_Type);
                           end if;
                           Emit_IO_Store_Item (Emit_Int_Convert (Ctx, To_String (R64), "i64", To_String (LTI.Pir_Type), False));
                        end;
                     else
                        Emit_IO_Range_Check_Data_Error (RF_Reg, "f64", Eff_Num_T);
                        declare
                           Out_V : constant String := Emit_Typed_Scalar_Convert
                             (Ctx, RF_Reg,
                              (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id), "f64",
                              LV.Ada_Type, To_String (LTI.Pir_Type), Check_Range => (LV.Ada_Type /= Eff_Num_T));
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
                                 IdSt : constant String := Pir_Emit.Next_Label (Ctx.E, "eg_is");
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
                                 QBad : constant String := Pir_Emit.Next_Reg (Ctx.E, "egqb");
                                 QP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq2");
                                 QB2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egb2");
                                 QNeq : constant String := Pir_Emit.Next_Reg (Ctx.E, "egqn");
                                 SU1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsu1");
                                 SU2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsu2");
                                 SUp  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsup");
                                 SL1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsl1");
                                 SL2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsl2");
                                 SLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egslo");
                                 SLet : constant String := Pir_Emit.Next_Reg (Ctx.E, "egslet");
                                 SBad : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsbd");
                                 St1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egst1");
                                 I1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egi1");
                                 PU1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egpu1");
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
                                 NPU  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egnpu");
                                 UsOk : constant String := Pir_Emit.Next_Reg (Ctx.E, "eguso");
                                 O1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego1");
                                 O2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego2");
                                 IdC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egic");
                                 N1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egn1");
                                 EndI : constant String := Pir_Emit.Next_Reg (Ctx.E, "egen");
                                 TL64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "egtl");
                                 E32  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ege3");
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
                                 -- RM A.10.10(15): Empty or whitespace-only string raises End_Error!
                                 Pir_Emit.Emit_Inst (Ctx.E, Emp & " = cmp_ge_s.i64 " & St & ", " & FLen64);
                                 Emit_Check_Fail_If (Ctx, Emp, "@__ada_exc_end_error");
                                 Pir_Emit.Emit_Inst (Ctx.E, PSt & " = ptr_add.i64 " & To_String (FV.Reg) & ", " & St);
                                 Pir_Emit.Emit_Inst (Ctx.E, BSt & " = load.i8 " & PSt & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, IsQ & " = cmp_eq.i8 " & BSt & ", 39");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & IsQ & ", " & ChQ & ", " & IdSt);
                                 Pir_Emit.Emit_Label (Ctx.E, ChQ);
                                 Pir_Emit.Emit_Inst (Ctx.E, QEnd & " = add.i64 " & St & ", 3");
                                 Pir_Emit.Emit_Inst (Ctx.E, QBad & " = cmp_gt_s.i64 " & QEnd & ", " & FLen64);
                                 Emit_Check_Fail_If (Ctx, QBad, "@__ada_exc_data_error");
                                 Pir_Emit.Emit_Inst (Ctx.E, QP2 & " = ptr_add.i64 " & PSt & ", 2");
                                 Pir_Emit.Emit_Inst (Ctx.E, QB2 & " = load.i8 " & QP2 & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, QNeq & " = cmp_ne.i8 " & QB2 & ", 39");
                                 Emit_Check_Fail_If (Ctx, QNeq, "@__ada_exc_data_error");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(" & QEnd & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, IdSt);
                                 Pir_Emit.Emit_Inst (Ctx.E, SU1 & " = cmp_ge_u.i8 " & BSt & ", 65");
                                 Pir_Emit.Emit_Inst (Ctx.E, SU2 & " = cmp_le_u.i8 " & BSt & ", 90");
                                 Pir_Emit.Emit_Inst (Ctx.E, SUp & " = and.i8 " & SU1 & ", " & SU2);
                                 Pir_Emit.Emit_Inst (Ctx.E, SL1 & " = cmp_ge_u.i8 " & BSt & ", 97");
                                 Pir_Emit.Emit_Inst (Ctx.E, SL2 & " = cmp_le_u.i8 " & BSt & ", 122");
                                 Pir_Emit.Emit_Inst (Ctx.E, SLo & " = and.i8 " & SL1 & ", " & SL2);
                                 Pir_Emit.Emit_Inst (Ctx.E, SLet & " = or.i8 " & SUp & ", " & SLo);
                                 Pir_Emit.Emit_Inst (Ctx.E, SBad & " = xor.i8 " & SLet & ", 1");
                                 Emit_Check_Fail_If (Ctx, SBad, "@__ada_exc_data_error");
                                 Pir_Emit.Emit_Inst (Ctx.E, St1 & " = add.i64 " & St & ", 1");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & IdLp & "(" & St1 & ", 0)");
                                 Pir_Emit.Emit_Label (Ctx.E, IdLp, I1 & ": i64, " & PU1 & ": i8");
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
                                 Pir_Emit.Emit_Inst (Ctx.E, NPU & " = xor.i8 " & PU1 & ", 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, UsOk & " = and.i8 " & Us & ", " & NPU);
                                 Pir_Emit.Emit_Inst (Ctx.E, O1 & " = or.i8 " & Up & ", " & Lo);
                                 Pir_Emit.Emit_Inst (Ctx.E, O2 & " = or.i8 " & Dg & ", " & UsOk);
                                 Pir_Emit.Emit_Inst (Ctx.E, IdC & " = or.i8 " & O1 & ", " & O2);
                                 Pir_Emit.Emit_Inst (Ctx.E, N1 & " = add.i64 " & I1 & ", 1");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & IdC & ", " & IdLp & "(" & N1 & ", " & Us & "), " & Done & "(" & I1 & ")");
                                 Pir_Emit.Emit_Label (Ctx.E, Done, EndI & ": i64");
                                 Pir_Emit.Emit_Inst (Ctx.E, TL64 & " = sub.i64 " & EndI & ", " & St);
                                 Pir_Emit.Emit_Inst (Ctx.E, E32  & " = trunc.i32 " & EndI);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & E32 & ", " & LTmp & ", align 4");
                                 Emit_Enum_Lookup_Data_Error (PSt, TL64, Tbl, Cnt, Pos);
                                 declare
                                    Rep     : constant String := Emit_Enum_Pos_To_Rep (Ctx, To_String (Pos), "i32", LV.Ada_Type);
                                    Rep_Pir : constant String := (if Length (LTI.Pir_Type) > 0 then To_String (LTI.Pir_Type) else "i32");
                                    Out_V   : constant String := Emit_Int_Convert (Ctx, Rep, Rep_Pir, To_String (LTI.Pir_Type), LTI.Is_Unsigned);
                                 begin
                                    Emit_IO_Range_Check_Data_Error (Out_V, To_String (LTI.Pir_Type), Eff_Num_T);
                                    if LV.Ada_Type /= Eff_Num_T then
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
                                 if Is_Mod then
                                    declare
                                       NegC : constant String := Pir_Emit.Next_Reg (Ctx.E, "mneg");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, NegC & " = cmp_lt_s.i64 " & To_String (RI) & ", 0");
                                       Emit_Check_Fail_If (Ctx, NegC, "@__ada_exc_data_error");
                                    end;
                                 end if;
                                 Emit_IO_Range_Check_Data_Error (To_String (RI), "i64", Eff_Num_T);
                                 if LV.Ada_Type /= Eff_Num_T then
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
                     W32   : constant String := Eval_IO_Int_Param ("width", "0");
                  begin
                     if Is_Flt then
                        declare
                           RF : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_float", F_Reg & ", " & W32, "f64", RF);
                           Emit_IO_Store_Real_F64 (To_String (RF));
                        end;
                     elsif Is_Enum then
                        -- RM A.10.10(4-9): Peek via Look_Ahead before consuming every token char
                        -- so file position stops right before any offending char and raises Data_Error!
                        declare
                           Cnt   : Natural := 0;
                           Tbl   : constant String := Ensure_Enum_Image_Table (Ctx, LV.Ada_Type, Cnt);
                           Buf   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egb");
                           EolP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egep");
                           SkLp  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_sk");
                           SkEol : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_el");
                           SkCh  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_ch");
                           SkWs  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_ws");
                           GotC  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_gc");
                           RdQ   : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_rq");
                           IdSt  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_is");
                           RdLp  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_rl");
                           ContL : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_ct");
                           WrB   : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_wb");
                           Done  : constant String := Pir_Emit.Next_Label (Ctx.E, "efg_dn");
                           C32   : Unbounded_String;
                           EolV  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egev");
                           IsEol : constant String := Pir_Emit.Next_Reg (Ctx.E, "egie");
                           EofR  : Unbounded_String;
                           IsEof : constant String := Pir_Emit.Next_Reg (Ctx.E, "egif");
                           Sp    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egs");
                           Tb    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egt");
                           Ws    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egws");
                           Ch0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egc0");
                           IsQ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq");
                           C1    : Unbounded_String;
                           E1V   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ege1");
                           E1B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egb1e");
                           C1G   : Unbounded_String;
                           B1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq1");
                           P1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egp1");
                           C2    : Unbounded_String;
                           E2V   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ege2");
                           E2B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egb2e");
                           Q2Ne  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egq2n");
                           QBad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egqbd");
                           P2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egp2");
                           SU1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsu1");
                           SU2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsu2");
                           SUp   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsup");
                           SL1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsl1");
                           SL2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsl2");
                           SLo   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egslo");
                           SLet  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egslt");
                           SBad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egsbd");
                           LenI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egln");
                           PrevU : constant String := Pir_Emit.Next_Reg (Ctx.E, "egpu");
                           Cn    : Unbounded_String;
                           EolNV : constant String := Pir_Emit.Next_Reg (Ctx.E, "egenv");
                           EolNB : constant String := Pir_Emit.Next_Reg (Ctx.E, "egenb");
                           Bn    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egbn");
                           A1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ega1");
                           A2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ega2");
                           Up    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egup");
                           Lo1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egl1");
                           Lo2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egl2");
                           Lo    : constant String := Pir_Emit.Next_Reg (Ctx.E, "eglo");
                           D1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egd1");
                           D2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egd2");
                           Dg    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egdg");
                           Us    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egus");
                           NPU   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egnpu");
                           UsOk  : constant String := Pir_Emit.Next_Reg (Ctx.E, "eguso");
                           O1    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego1");
                           O2    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ego2");
                           IdC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egic");
                           SpOk  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egso");
                           Keep  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egkp");
                           EP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "egwp");
                           Nxt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egnx");
                           FLen  : constant String := Pir_Emit.Next_Reg (Ctx.E, "egfl");
                           Pos   : Unbounded_String;
                           IgnC  : Unbounded_String;
                        begin
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, Buf & " = alloca [128 x i8], align 1");
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, EolP & " = alloca i32, align 4");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & SkLp);
                           Pir_Emit.Emit_Label (Ctx.E, SkLp);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_look_ahead", F_Reg & ", " & EolP, "i32", C32);
                           Pir_Emit.Emit_Inst (Ctx.E, EolV & " = load.i32 " & EolP & ", align 4");
                           Pir_Emit.Emit_Inst (Ctx.E, IsEol & " = cmp_ne.i32 " & EolV & ", 0");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & IsEol & ", " & SkEol & ", " & SkCh);
                           Pir_Emit.Emit_Label (Ctx.E, SkEol);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_eof", F_Reg, "i32", EofR);
                           Pir_Emit.Emit_Inst (Ctx.E, IsEof & " = cmp_ne.i32 " & To_String (EofR) & ", 0");
                           Emit_Check_Fail_If (Ctx, IsEof, "@__ada_exc_end_error");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_skip_line", F_Reg & ", 1", "void", Dummy);
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & SkLp);
                           Pir_Emit.Emit_Label (Ctx.E, SkCh);
                           Pir_Emit.Emit_Inst (Ctx.E, Sp & " = cmp_eq.i32 " & To_String (C32) & ", 32");
                           Pir_Emit.Emit_Inst (Ctx.E, Tb & " = cmp_eq.i32 " & To_String (C32) & ", 9");
                           Pir_Emit.Emit_Inst (Ctx.E, Ws & " = or.i8 " & Sp & ", " & Tb);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Ws & ", " & SkWs & ", " & GotC);
                           Pir_Emit.Emit_Label (Ctx.E, SkWs);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", IgnC);
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & SkLp);
                           Pir_Emit.Emit_Label (Ctx.E, GotC);
                           Pir_Emit.Emit_Inst (Ctx.E, Ch0 & " = trunc.i8 " & To_String (C32));
                           Pir_Emit.Emit_Inst (Ctx.E, IsQ & " = cmp_eq.i8 " & Ch0 & ", 39");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & IsQ & ", " & RdQ & ", " & IdSt);
                           Pir_Emit.Emit_Label (Ctx.E, RdQ);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", IgnC);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 39, " & Buf & ", align 1");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_look_ahead", F_Reg & ", " & EolP, "i32", C1);
                           Pir_Emit.Emit_Inst (Ctx.E, E1V & " = load.i32 " & EolP & ", align 4");
                           Pir_Emit.Emit_Inst (Ctx.E, E1B & " = cmp_ne.i32 " & E1V & ", 0");
                           Emit_Check_Fail_If (Ctx, E1B, "@__ada_exc_data_error");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", C1G);
                           Pir_Emit.Emit_Inst (Ctx.E, B1 & " = trunc.i8 " & To_String (C1G));
                           Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & Buf & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & B1 & ", " & P1 & ", align 1");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_look_ahead", F_Reg & ", " & EolP, "i32", C2);
                           Pir_Emit.Emit_Inst (Ctx.E, E2V & " = load.i32 " & EolP & ", align 4");
                           Pir_Emit.Emit_Inst (Ctx.E, E2B & " = cmp_ne.i32 " & E2V & ", 0");
                           Pir_Emit.Emit_Inst (Ctx.E, Q2Ne & " = cmp_ne.i32 " & To_String (C2) & ", 39");
                           Pir_Emit.Emit_Inst (Ctx.E, QBad & " = or.i8 " & E2B & ", " & Q2Ne);
                           Emit_Check_Fail_If (Ctx, QBad, "@__ada_exc_data_error");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", IgnC);
                           Pir_Emit.Emit_Inst (Ctx.E, P2 & " = ptr_add.i64 " & Buf & ", 2");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 39, " & P2 & ", align 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done & "(3)");
                           Pir_Emit.Emit_Label (Ctx.E, IdSt);
                           Pir_Emit.Emit_Inst (Ctx.E, SU1 & " = cmp_ge_u.i8 " & Ch0 & ", 65");
                           Pir_Emit.Emit_Inst (Ctx.E, SU2 & " = cmp_le_u.i8 " & Ch0 & ", 90");
                           Pir_Emit.Emit_Inst (Ctx.E, SUp & " = and.i8 " & SU1 & ", " & SU2);
                           Pir_Emit.Emit_Inst (Ctx.E, SL1 & " = cmp_ge_u.i8 " & Ch0 & ", 97");
                           Pir_Emit.Emit_Inst (Ctx.E, SL2 & " = cmp_le_u.i8 " & Ch0 & ", 122");
                           Pir_Emit.Emit_Inst (Ctx.E, SLo & " = and.i8 " & SL1 & ", " & SL2);
                           Pir_Emit.Emit_Inst (Ctx.E, SLet & " = or.i8 " & SUp & ", " & SLo);
                           Pir_Emit.Emit_Inst (Ctx.E, SBad & " = xor.i8 " & SLet & ", 1");
                           Emit_Check_Fail_If (Ctx, SBad, "@__ada_exc_data_error");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", IgnC);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Ch0 & ", " & Buf & ", align 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & RdLp & "(1, 0)");
                           Pir_Emit.Emit_Label (Ctx.E, RdLp, LenI & ": i64, " & PrevU & ": i8");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_look_ahead", F_Reg & ", " & EolP, "i32", Cn);
                           Pir_Emit.Emit_Inst (Ctx.E, EolNV & " = load.i32 " & EolP & ", align 4");
                           Pir_Emit.Emit_Inst (Ctx.E, EolNB & " = cmp_ne.i32 " & EolNV & ", 0");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & EolNB & ", " & Done & "(" & LenI & "), " & ContL);
                           Pir_Emit.Emit_Label (Ctx.E, ContL);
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
                           Pir_Emit.Emit_Inst (Ctx.E, NPU & " = xor.i8 " & PrevU & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, UsOk & " = and.i8 " & Us & ", " & NPU);
                           Pir_Emit.Emit_Inst (Ctx.E, O1 & " = or.i8 " & Up & ", " & Lo);
                           Pir_Emit.Emit_Inst (Ctx.E, O2 & " = or.i8 " & Dg & ", " & UsOk);
                           Pir_Emit.Emit_Inst (Ctx.E, IdC & " = or.i8 " & O1 & ", " & O2);
                           Pir_Emit.Emit_Inst (Ctx.E, SpOk & " = cmp_lt_s.i64 " & LenI & ", 127");
                           Pir_Emit.Emit_Inst (Ctx.E, Keep & " = and.i8 " & IdC & ", " & SpOk);
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Keep & ", " & WrB & ", " & Done & "(" & LenI & ")");
                           Pir_Emit.Emit_Label (Ctx.E, WrB);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_char", F_Reg, "i32", IgnC);
                           Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & Buf & ", " & LenI);
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Bn & ", " & EP & ", align 1");
                           Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & LenI & ", 1");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & RdLp & "(" & Nxt & ", " & Us & ")");
                           Pir_Emit.Emit_Label (Ctx.E, Done, FLen & ": i64");
                           Emit_Enum_Lookup_Data_Error (Buf, FLen, Tbl, Cnt, Pos);
                           declare
                              Rep     : constant String := Emit_Enum_Pos_To_Rep (Ctx, To_String (Pos), "i32", LV.Ada_Type);
                              Rep_Pir : constant String := (if Length (LTI.Pir_Type) > 0 then To_String (LTI.Pir_Type) else "i32");
                              Out_V   : constant String := Emit_Int_Convert (Ctx, Rep, Rep_Pir, To_String (LTI.Pir_Type), LTI.Is_Unsigned);
                           begin
                              Emit_IO_Range_Check_Data_Error (Out_V, To_String (LTI.Pir_Type), Eff_Num_T);
                              if LV.Ada_Type /= Eff_Num_T then
                                 Emit_Range_Check (Ctx, Out_V, To_String (LTI.Pir_Type), LV.Ada_Type);
                              end if;
                              Emit_IO_Store_Item (Out_V);
                           end;
                        end;
                     else
                        declare
                           RI : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_tio_get_int", F_Reg & ", " & W32, "i64", RI);
                           if Is_Mod then
                              declare
                                 NegC : constant String := Pir_Emit.Next_Reg (Ctx.E, "mneg");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, NegC & " = cmp_lt_s.i64 " & To_String (RI) & ", 0");
                                 Emit_Check_Fail_If (Ctx, NegC, "@__ada_exc_data_error");
                              end;
                           end if;
                           Emit_IO_Range_Check_Data_Error (To_String (RI), "i64", Eff_Num_T);
                           if LV.Ada_Type /= Eff_Num_T then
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
            Elem_T     : constant Node_Id := Get_Generic_Actual_Type (Subp_Decl, 1);
            Elem_TI    : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
            Is_Dyn_Arr : constant Boolean :=
              Elem_TI.Kind = TK_Constrained_Array and then Elem_TI.Is_Dynamic;
            Is_Unc_Arr : constant Boolean :=
              Elem_TI.Kind = TK_Unconstrained_Array;
            Elem_Sz    : constant Natural := Natural'Max (1, Elem_Storage_Size (Elem_TI));
            Dummy      : Unbounded_String;

            function Emit_Dyn_Type_Bytes return String is
               ND      : constant Natural := Natural'Max (1, Elem_TI.NDims);
               Comp_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_TI.Elem_Type);
               Comp_Sz : constant Natural :=
                 (if Elem_TI.Comp_Stride > 0 then Elem_TI.Comp_Stride
                  else Natural'Max (1, Elem_Storage_Size (Comp_TI)));
               Dummy_V       : Expr_Val;
               Firsts, Lasts : Str_Array;
               Tot_El, Tot_B : Unbounded_String;
            begin
               Dummy_V.Kind     := EK_Addr;
               Dummy_V.Ada_Type := Elem_T;
               Dummy_V.NDims    := ND;
               for D in 1 .. ND loop
                  A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy_V, D, Firsts (D), Lasts (D));
               end loop;
               A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Comp_Sz, Tot_El, Tot_B);
               return To_String (Tot_B);
            end Emit_Dyn_Type_Bytes;

            function Emit_Dyn_Val_Bytes (V : Expr_Val; T_Info : Type_Info) return String is
               ND      : constant Natural := Natural'Max (1, (if V.NDims > 0 then V.NDims else T_Info.NDims));
               Comp_TI : constant Type_Info := Get_Type_Info (Ctx, T_Info.Elem_Type);
               Comp_Sz : constant Natural :=
                 (if T_Info.Comp_Stride > 0 then T_Info.Comp_Stride
                  else Natural'Max (1, Elem_Storage_Size (Comp_TI)));
               Firsts, Lasts : Str_Array;
               Tot_El, Tot_B : Unbounded_String;
            begin
               for D in 1 .. ND loop
                  A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, V, D, Firsts (D), Lasts (D));
               end loop;
               A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Comp_Sz, Tot_El, Tot_B);
               return To_String (Tot_B);
            end Emit_Dyn_Val_Bytes;
         begin
            if Subp_Low = "create" or else Subp_Low = "open" then
               Handled := True;
               declare
                  Is_Seq : constant Boolean := (Pkg_Path = "ada.sequential_io" or else Pkg_Path = "sequential_io");
                  FE     : constant Node_Id := Formal_By_Name (Formals, "file");
                  ME     : constant Node_Id := Formal_By_Name (Formals, "mode");
                  NE     : constant Node_Id := Formal_By_Name (Formals, "name");
                  FLV    : constant Expr_Val := Emit_LValue (Ctx, FE);
                  Old_FH : constant String := Pir_Emit.Next_Reg (Ctx.E, "bofh");
                  MV     : constant Expr_Val := (if Node_Valid (ME) then Emit_Expr (Ctx, ME) else (others => <>));
                  M32    : constant String :=
                    (if Node_Valid (ME) then Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", True) else "1");
                  NP     : Unbounded_String := To_Unbounded_String ("null");
                  NL32   : Unbounded_String := To_Unbounded_String ("0");
                  Fn     : constant String :=
                    (if Is_Seq then
                       (if Subp_Low = "create" then "@__ada_seq_create" else "@__ada_seq_open")
                     else
                       (if Subp_Low = "create" then "@__ada_dir_create" else "@__ada_dir_open"));
                  ESz_R  : constant String :=
                    (if Is_Dyn_Arr then Emit_Dyn_Type_Bytes else Pir_Emit.Img (Elem_Sz));
                  FH     : Unbounded_String;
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
                  Pir_Emit.Emit_Inst (Ctx.E, Old_FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  Emit_Call_Or_Invoke
                    (Ctx, Fn,
                     Old_FH & ", " & M32 & ", " & To_String (NP) & ", " & To_String (NL32) & ", " & ESz_R,
                     "i64", FH);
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
                        elsif Is_Unc_Arr then
                           -- RM A.8.2: Unconstrained array element — read header (bounds + byte length),
                           -- verify per-dimension lengths match Item (Data_Error on mismatch), then read data.
                           declare
                              LV            : constant Expr_Val  := Emit_LValue (Ctx, IE);
                              ND            : constant Natural   := Natural'Max (1, (if LV.NDims > 0 then LV.NDims else Elem_TI.NDims));
                              Comp_TI       : constant Type_Info := Get_Type_Info (Ctx, Elem_TI.Elem_Type);
                              Comp_Sz       : constant Natural   :=
                                (if Elem_TI.Comp_Stride > 0 then Elem_TI.Comp_Stride
                                 else Natural'Max (1, Elem_Storage_Size (Comp_TI)));
                              Hdr_Words     : constant Natural   := 2 * ND + 1;
                              Hdr_Bytes     : constant Natural   := Hdr_Words * 8;
                              Hdr_R         : constant String    := Pir_Emit.Next_Reg (Ctx.E, "suh");
                              Firsts, Lasts : Str_Array;
                              Tot_El, Dst_B : Unbounded_String;
                              RBP           : constant String    := Pir_Emit.Next_Reg (Ctx.E, "surbp");
                              RBV           : constant String    := Pir_Emit.Next_Reg (Ctx.E, "surbv");
                              BMis          : constant String    := Pir_Emit.Next_Reg (Ctx.E, "subm");
                           begin
                              Pir_Emit.Emit_Entry_Alloca
                                (Ctx.E, Hdr_R & " = alloca [" & Pir_Emit.Img (Hdr_Words) & " x i64], align 8");
                              for D in 1 .. ND loop
                                 A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, LV, D, Firsts (D), Lasts (D));
                              end loop;
                              A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Comp_Sz, Tot_El, Dst_B);
                              Emit_Call_Or_Invoke
                                (Ctx, "@__ada_bio_read",
                                 To_String (FH_V.Reg) & ", " & Hdr_R & ", " & Pir_Emit.Img (Hdr_Bytes) & ", 0",
                                 "void", Dummy);
                              for D in 1 .. ND loop
                                 declare
                                    PLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "suplo");
                                    PHi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "suphi");
                                    RLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "surlo");
                                    RHi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "surhi");
                                    Mis  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sudm");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, PLo & " = elem_ptr i64, " & Hdr_R & ", " & Pir_Emit.Img (2 * (D - 1)));
                                    Pir_Emit.Emit_Inst (Ctx.E, PHi & " = elem_ptr i64, " & Hdr_R & ", " & Pir_Emit.Img (2 * (D - 1) + 1));
                                    Pir_Emit.Emit_Inst (Ctx.E, RLo & " = load.i64 " & PLo & ", align 8");
                                    Pir_Emit.Emit_Inst (Ctx.E, RHi & " = load.i64 " & PHi & ", align 8");
                                    declare
                                       RLen : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, RLo, RHi);
                                       DLen : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (Firsts (D)), To_String (Lasts (D)));
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & RLen & ", " & DLen);
                                       Emit_Check_Fail_If (Ctx, Mis, "@__ada_exc_data_error");
                                    end;
                                 end;
                              end loop;
                              Pir_Emit.Emit_Inst (Ctx.E, RBP & " = elem_ptr i64, " & Hdr_R & ", " & Pir_Emit.Img (2 * ND));
                              Pir_Emit.Emit_Inst (Ctx.E, RBV & " = load.i64 " & RBP & ", align 8");
                              Pir_Emit.Emit_Inst (Ctx.E, BMis & " = cmp_ne.i64 " & RBV & ", " & To_String (Dst_B));
                              Emit_Check_Fail_If (Ctx, BMis, "@__ada_exc_data_error");
                              Emit_Call_Or_Invoke
                                (Ctx, "@__ada_bio_read",
                                 To_String (FH_V.Reg) & ", " & To_String (LV.Reg) & ", " & To_String (Dst_B) & ", 0",
                                 "void", Dummy);
                           end;
                        else
                           declare
                              LV     : constant Expr_Val  := Emit_LValue (Ctx, IE);
                              LTI    : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                              Sz_Arg : Unbounded_String;
                           begin
                              Ptr_R := LV.Reg;
                              if LTI.Kind = TK_Constrained_Array and then LTI.Is_Dynamic then
                                 Sz_Arg := To_Unbounded_String (Emit_Dyn_Val_Bytes (LV, LTI));
                              elsif Is_Dyn_Arr then
                                 Sz_Arg := To_Unbounded_String (Emit_Dyn_Type_Bytes);
                              else
                                 ISz := Natural'Max (1, Elem_Storage_Size (LTI));
                                 Sz_Arg := To_Unbounded_String (Pir_Emit.Img (ISz));
                              end if;
                              Emit_Call_Or_Invoke
                                (Ctx, "@__ada_bio_read",
                                 To_String (FH_V.Reg) & ", " & To_String (Ptr_R) & ", " & To_String (Sz_Arg) & ", " & To_String (Idx64),
                                 "void", Dummy);
                           end;
                        end if;
                     end;
                  elsif Is_Unc_Arr then
                     -- RM A.8.2: Unconstrained array element — write header (bounds + byte length) then data.
                     declare
                        IV            : constant Expr_Val  := Emit_Expr (Ctx, IE, Elem_T);
                        ND            : constant Natural   := Natural'Max (1, (if IV.NDims > 0 then IV.NDims else Elem_TI.NDims));
                        Comp_TI       : constant Type_Info := Get_Type_Info (Ctx, Elem_TI.Elem_Type);
                        Comp_Sz       : constant Natural   :=
                          (if Elem_TI.Comp_Stride > 0 then Elem_TI.Comp_Stride
                           else Natural'Max (1, Elem_Storage_Size (Comp_TI)));
                        Hdr_Words     : constant Natural   := 2 * ND + 1;
                        Hdr_Bytes     : constant Natural   := Hdr_Words * 8;
                        Hdr_R         : constant String    := Pir_Emit.Next_Reg (Ctx.E, "suwh");
                        Firsts, Lasts : Str_Array;
                        Tot_El, Tot_B : Unbounded_String;
                        WBP           : constant String    := Pir_Emit.Next_Reg (Ctx.E, "suwbp");
                     begin
                        Pir_Emit.Emit_Entry_Alloca
                          (Ctx.E, Hdr_R & " = alloca [" & Pir_Emit.Img (Hdr_Words) & " x i64], align 8");
                        for D in 1 .. ND loop
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, IV, D, Firsts (D), Lasts (D));
                           declare
                              PLo : constant String := Pir_Emit.Next_Reg (Ctx.E, "suwlo");
                              PHi : constant String := Pir_Emit.Next_Reg (Ctx.E, "suwhi");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, PLo & " = elem_ptr i64, " & Hdr_R & ", " & Pir_Emit.Img (2 * (D - 1)));
                              Pir_Emit.Emit_Inst (Ctx.E, PHi & " = elem_ptr i64, " & Hdr_R & ", " & Pir_Emit.Img (2 * (D - 1) + 1));
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (Firsts (D)) & ", " & PLo & ", align 8");
                              Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (Lasts (D)) & ", " & PHi & ", align 8");
                           end;
                        end loop;
                        A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Comp_Sz, Tot_El, Tot_B);
                        Pir_Emit.Emit_Inst (Ctx.E, WBP & " = elem_ptr i64, " & Hdr_R & ", " & Pir_Emit.Img (2 * ND));
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (Tot_B) & ", " & WBP & ", align 8");
                        Emit_Call_Or_Invoke
                          (Ctx, "@__ada_bio_write",
                           To_String (FH_V.Reg) & ", " & Hdr_R & ", " & Pir_Emit.Img (Hdr_Bytes) & ", 0",
                           "void", Dummy);
                        Emit_Call_Or_Invoke
                          (Ctx, "@__ada_bio_write",
                           To_String (FH_V.Reg) & ", " & To_String (IV.Reg) & ", " & To_String (Tot_B) & ", 0",
                           "void", Dummy);
                     end;
                  else
                     declare
                        IV     : constant Expr_Val  := Emit_Expr (Ctx, IE, Elem_T);
                        ET     : constant Node_Id   := (if Node_Valid (Elem_T) then Elem_T else IV.Ada_Type);
                        ETI    : constant Type_Info := Get_Type_Info (Ctx, ET);
                        Sz_Arg : Unbounded_String;
                     begin
                        if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then
                           Sz_Arg := To_Unbounded_String (Emit_Dyn_Val_Bytes (IV, ETI));
                        elsif Is_Dyn_Arr then
                           Sz_Arg := To_Unbounded_String (Emit_Dyn_Type_Bytes);
                        else
                           ISz := Natural'Max (1, Elem_Storage_Size (ETI));
                           Sz_Arg := To_Unbounded_String (Pir_Emit.Img (ISz));
                        end if;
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
                        Emit_Call_Or_Invoke
                          (Ctx, "@__ada_bio_write",
                           To_String (FH_V.Reg) & ", " & To_String (Ptr_R) & ", " & To_String (Sz_Arg) & ", " & To_String (Idx64),
                           "void", Dummy);
                     end;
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
      -- 6b. Ada.Streams.Stream_IO, Ada.Text_IO.Text_Streams, Ada.Storage_IO
      -- =====================================================================
      if Pkg_Path = "ada.streams.stream_io" then
         declare
            Dummy : Unbounded_String;
         begin
            if Subp_Low = "create" or else Subp_Low = "open" then
               Handled := True;
               declare
                  FE     : constant Node_Id := Formal_By_Name (Formals, "file");
                  ME     : constant Node_Id := Formal_By_Name (Formals, "mode");
                  NE     : constant Node_Id := Formal_By_Name (Formals, "name");
                  FLV    : constant Expr_Val := Emit_LValue (Ctx, FE);
                  Old_FH : constant String := Pir_Emit.Next_Reg (Ctx.E, "sofh");
                  MV     : constant Expr_Val := (if Node_Valid (ME) then Emit_Expr (Ctx, ME) else (others => <>));
                  M32    : constant String :=
                    (if Node_Valid (ME) then Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", True) else "1");
                  NP     : Unbounded_String := To_Unbounded_String ("null");
                  NL32   : Unbounded_String := To_Unbounded_String ("0");
                  Fn     : constant String := (if Subp_Low = "create" then "@__ada_seq_create" else "@__ada_seq_open");
                  FH     : Unbounded_String;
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
                  Pir_Emit.Emit_Inst (Ctx.E, Old_FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  Emit_Call_Or_Invoke (Ctx, Fn, Old_FH & ", " & M32 & ", " & To_String (NP) & ", " & To_String (NL32) & ", 1", "i64", FH);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (FH) & ", " & To_String (FLV.Reg) & ", align 8");
                  -- RM A.12.1(29): Open/Create with Append_File sets initial Index to Size + 1
                  declare
                     IsApp : constant String := Pir_Emit.Next_Reg (Ctx.E, "soa");
                     LApp  : constant String := Pir_Emit.Next_Label (Ctx.E, "so_ap");
                     LDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "so_dn");
                     Sz64  : Unbounded_String;
                     EndI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "soe");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, IsApp & " = cmp_eq.i32 " & M32 & ", 2");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & IsApp & ", " & LApp & ", " & LDn);
                     Pir_Emit.Emit_Label (Ctx.E, LApp);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_bio_size", To_String (FH), "i64", Sz64);
                     Pir_Emit.Emit_Inst (Ctx.E, EndI & " = add.i64 " & To_String (Sz64) & ", 1");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_bio_set_index", To_String (FH) & ", " & EndI, "void", Dummy);
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & LDn);
                     Pir_Emit.Emit_Label (Ctx.E, LDn);
                  end;
                  return Res;
               end;
            elsif Subp_Low = "close" or else Subp_Low = "delete" then
               Handled := True;
               declare
                  FLV : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "file"));
                  FH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sf");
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
                  FH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sf");
                  M32 : Unbounded_String := To_Unbounded_String ("-1");
                  CurM : Unbounded_String;
                  IsApp : constant String := Pir_Emit.Next_Reg (Ctx.E, "sra");
                  LApp  : constant String := Pir_Emit.Next_Label (Ctx.E, "sr_ap");
                  LDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "sr_dn");
                  Sz64  : Unbounded_String;
                  EndI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sre");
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
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_mode", FH, "i32", CurM);
                  Pir_Emit.Emit_Inst (Ctx.E, IsApp & " = cmp_eq.i32 " & To_String (CurM) & ", 2");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & IsApp & ", " & LApp & ", " & LDn);
                  Pir_Emit.Emit_Label (Ctx.E, LApp);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_size", FH, "i64", Sz64);
                  Pir_Emit.Emit_Inst (Ctx.E, EndI & " = add.i64 " & To_String (Sz64) & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_set_index", FH & ", " & EndI, "void", Dummy);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & LDn);
                  Pir_Emit.Emit_Label (Ctx.E, LDn);
                  return Res;
               end;
            elsif Subp_Low = "set_mode" then
               Handled := True;
               declare
                  FLV   : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "file"));
                  MV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "mode"));
                  FH    : constant String := Pir_Emit.Next_Reg (Ctx.E, "smf");
                  M32   : constant String := Emit_Int_Convert (Ctx, To_String (MV.Reg), To_String (MV.Pir_Type), "i32", True);
                  ChkM  : Unbounded_String;
                  FPtr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "smp");
                  MPtr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "smm");
                  IsApp : constant String := Pir_Emit.Next_Reg (Ctx.E, "sma");
                  LApp  : constant String := Pir_Emit.Next_Label (Ctx.E, "sm_ap");
                  LDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "sm_dn");
                  Sz64  : Unbounded_String;
                  EndI  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sme");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, FH & " = load.i64 " & To_String (FLV.Reg) & ", align 8");
                  -- Check file is open (raises Status_Error if not)
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_mode", FH, "i32", ChkM);
                  Pir_Emit.Emit_Inst (Ctx.E, FPtr & " = inttoptr.ptr " & FH);
                  Pir_Emit.Emit_Inst (Ctx.E, MPtr & " = ptr_add.i64 " & FPtr & ", 4");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & M32 & ", " & MPtr & ", align 4");
                  Pir_Emit.Emit_Inst (Ctx.E, IsApp & " = cmp_eq.i32 " & M32 & ", 2");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & IsApp & ", " & LApp & ", " & LDn);
                  Pir_Emit.Emit_Label (Ctx.E, LApp);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_size", FH, "i64", Sz64);
                  Pir_Emit.Emit_Inst (Ctx.E, EndI & " = add.i64 " & To_String (Sz64) & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_set_index", FH & ", " & EndI, "void", Dummy);
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & LDn);
                  Pir_Emit.Emit_Label (Ctx.E, LDn);
                  return Res;
               end;
            elsif Subp_Low = "is_open" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  R32  : Unbounded_String;
                  B    : constant String := Pir_Emit.Next_Reg (Ctx.E, "sio");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_is_open", To_String (FH_V.Reg), "i32", R32, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, B & " = cmp_ne.i32 " & To_String (R32) & ", 0");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                  Res.Reg := To_Unbounded_String (B);
                  return Res;
               end;
            elsif Subp_Low = "end_of_file" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  R32  : Unbounded_String;
                  B    : constant String := Pir_Emit.Next_Reg (Ctx.E, "se");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_eof", To_String (FH_V.Reg), "i32", R32);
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
            elsif Subp_Low = "flush" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_tio_flush", To_String (FH_V.Reg), "void", Dummy);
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
            elsif Subp_Low = "read" then
               Handled := True;
               declare
                  FH_V  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  ILV   : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "item"));
                  LLV   : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "last"));
                  FromE : constant Node_Id  := Formal_By_Name (Formals, "from");
                  F64, L64 : Unbounded_String;
                  EofC  : Unbounded_String;
                  Cur64 : Unbounded_String;
                  Sz64  : Unbounded_String;
                  Cur0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "src0");
                  Rem0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "srr0");
                  Rem64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "srr");
                  NR    : constant String := Pir_Emit.Next_Reg (Ctx.E, "srn");
                  HasR  : constant String := Pir_Emit.Next_Reg (Ctx.E, "srh");
                  DoRd  : constant String := Pir_Emit.Next_Label (Ctx.E, "sr_do");
                  DnRd  : constant String := Pir_Emit.Next_Label (Ctx.E, "sr_dn");
                  Adj   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sra");
                  OutL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "srl");
                  LTI   : constant Type_Info := Get_Type_Info (Ctx, LLV.Ada_Type);
               begin
                  if Node_Valid (FromE) then
                     declare
                        FV  : constant Expr_Val := Emit_Expr (Ctx, FromE);
                        Fr6 : constant String := Emit_Widen_To_I64 (Ctx, To_String (FV.Reg), To_String (FV.Pir_Type), False);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_bio_set_index", To_String (FH_V.Reg) & ", " & Fr6, "void", Dummy);
                     end;
                  end if;
                  A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, ILV, 1, F64, L64);
                  declare
                     Len64 : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_bio_eof", To_String (FH_V.Reg), "i32", EofC);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_bio_index", To_String (FH_V.Reg), "i64", Cur64);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_bio_size", To_String (FH_V.Reg), "i64", Sz64);
                     Pir_Emit.Emit_Inst (Ctx.E, Cur0  & " = sub.i64 " & To_String (Cur64) & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, Rem0  & " = sub.i64 " & To_String (Sz64) & ", " & Cur0);
                     Pir_Emit.Emit_Inst (Ctx.E, Rem64 & " = max_s.i64 " & Rem0 & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, NR    & " = min_s.i64 " & Len64 & ", " & Rem64);
                     Pir_Emit.Emit_Inst (Ctx.E, HasR  & " = cmp_gt_s.i64 " & NR & ", 0");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & HasR & ", " & DoRd & ", " & DnRd);
                     Pir_Emit.Emit_Label (Ctx.E, DoRd);
                     Emit_Call_Or_Invoke
                       (Ctx, "@__ada_bio_read", To_String (FH_V.Reg) & ", " & To_String (ILV.Reg) & ", " & NR & ", 0", "void", Dummy);
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & DnRd);
                     Pir_Emit.Emit_Label (Ctx.E, DnRd);
                     Pir_Emit.Emit_Inst (Ctx.E, Adj  & " = add.i64 " & To_String (F64) & ", " & NR);
                     Pir_Emit.Emit_Inst (Ctx.E, OutL & " = sub.i64 " & Adj & ", 1");
                     declare
                        LV_O : constant String := Emit_Int_Convert (Ctx, OutL, "i64", To_String (LTI.Pir_Type), False);
                     begin
                        Pir_Emit.Emit_Inst
                          (Ctx.E, "store." & To_String (LTI.Pir_Type) & " " & LV_O
                           & ", " & To_String (LLV.Reg) & ", align " & Pir_Emit.Img (LTI.Align));
                     end;
                  end;
                  return Res;
               end;
            elsif Subp_Low = "write" then
               Handled := True;
               declare
                  FH_V : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  IV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "item"));
                  ToE  : constant Node_Id  := Formal_By_Name (Formals, "to");
                  SP, SL : Unbounded_String;
               begin
                  if Node_Valid (ToE) then
                     declare
                        TV  : constant Expr_Val := Emit_Expr (Ctx, ToE);
                        T64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), False);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_bio_set_index", To_String (FH_V.Reg) & ", " & T64, "void", Dummy);
                     end;
                  end if;
                  Get_Str_Ptr_Len64 (Ctx, IV, SP, SL);
                  Emit_Call_Or_Invoke
                    (Ctx, "@__ada_bio_write", To_String (FH_V.Reg) & ", " & To_String (SP) & ", " & To_String (SL) & ", 0", "void", Dummy);
                  return Res;
               end;
            elsif Subp_Low = "stream" then
               Handled := True;
               declare
                  FH_V    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
                  ChkM    : Unbounded_String;
                  Tag_Sym : constant String := Ensure_File_Stream_Tag (Ctx, Is_Text => False);
                  Obj     : Unbounded_String;
                  Tag_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "stgt");
                  FHP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "stfp");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_bio_mode", To_String (FH_V.Reg), "i32", ChkM);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", "16", "ptr", Obj, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = addr " & Tag_Sym);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & Tag_R & ", " & To_String (Obj) & ", align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, FHP & " = ptr_add.i64 " & To_String (Obj) & ", 8");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (FH_V.Reg) & ", " & FHP & ", align 8");
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
                  Res.Reg := Obj;
                  return Res;
               end;
            end if;
         end;
      end if;

      if Pkg_Path = "ada.text_io.text_streams" or else Pkg_Path = "text_io.text_streams" then
         if Subp_Low = "stream" then
            Handled := True;
            declare
               FH_V    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "file"));
               ChkM    : Unbounded_String;
               Tag_Sym : constant String := Ensure_File_Stream_Tag (Ctx, Is_Text => True);
               Obj     : Unbounded_String;
               Tag_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tstg");
               FHP     : constant String := Pir_Emit.Next_Reg (Ctx.E, "tsfp");
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_tio_mode", To_String (FH_V.Reg), "i32", ChkM);
               Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", "16", "ptr", Obj, Nounwind => True);
               Pir_Emit.Emit_Inst (Ctx.E, Tag_R & " = addr " & Tag_Sym);
               Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & Tag_R & ", " & To_String (Obj) & ", align 8");
               Pir_Emit.Emit_Inst (Ctx.E, FHP & " = ptr_add.i64 " & To_String (Obj) & ", 8");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & To_String (FH_V.Reg) & ", " & FHP & ", align 8");
               Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
               Res.Reg := Obj;
               return Res;
            end;
         end if;
      end if;

      if Pkg_Path = "ada.storage_io" then
         declare
            Elem_T  : constant Node_Id := Get_Generic_Actual_Type (Subp_Decl, 1);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
            Elem_Sz : constant Natural := Natural'Max (1, Elem_Storage_Size (Elem_TI));
         begin
            if Subp_Low = "write" then
               Handled := True;
               declare
                  BLV : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "buffer"));
                  IV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "item"), Elem_T);
                  BP, BL64 : Unbounded_String;
                  TooS : constant String := Pir_Emit.Next_Reg (Ctx.E, "siow");
                  SrcP : Unbounded_String;
               begin
                  Get_Str_Ptr_Len64 (Ctx, BLV, BP, BL64);
                  Pir_Emit.Emit_Inst (Ctx.E, TooS & " = cmp_lt_s.i64 " & To_String (BL64) & ", " & Pir_Emit.Img (Elem_Sz));
                  Emit_Check_Fail_If (Ctx, TooS, "@__ada_exc_data_error");
                  Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (BP) & ", 0, " & To_String (BL64) & ", align 1");
                  if IV.Kind = EK_Scalar then
                     declare
                        PT  : constant String := (if Length (Elem_TI.Pir_Type) > 0 then To_String (Elem_TI.Pir_Type) else To_String (IV.Pir_Type));
                        Aln : constant Natural := Natural'Max (1, Elem_TI.Align);
                        Tmp : constant String := Pir_Emit.Next_Reg (Ctx.E, "siot");
                        Val : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (IV.Reg), IV.Ada_Type, To_String (IV.Pir_Type), Elem_T, PT, Check_Range => Ctx.Enable_Checks);
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & PT & ", align " & Pir_Emit.Img (Aln));
                        Pir_Emit.Emit_Inst (Ctx.E, "store." & PT & " " & Val & ", " & Tmp & ", align " & Pir_Emit.Img (Aln));
                        SrcP := To_Unbounded_String (Tmp);
                     end;
                  else
                     SrcP := IV.Reg;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (BP) & ", " & To_String (SrcP) & ", " & Pir_Emit.Img (Elem_Sz) & ", align 1");
                  return Res;
               end;
            elsif Subp_Low = "read" then
               Handled := True;
               declare
                  BV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "buffer"));
                  ILV : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "item"));
                  BP, BL64 : Unbounded_String;
                  TooS : constant String := Pir_Emit.Next_Reg (Ctx.E, "sior");
                  ISz  : constant Natural := Natural'Max (1, Elem_Storage_Size (Get_Type_Info (Ctx, ILV.Ada_Type)));
                  CSz  : constant Natural := Natural'Min (Elem_Sz, ISz);
               begin
                  Get_Str_Ptr_Len64 (Ctx, BV, BP, BL64);
                  Pir_Emit.Emit_Inst (Ctx.E, TooS & " = cmp_lt_s.i64 " & To_String (BL64) & ", " & Pir_Emit.Img (CSz));
                  Emit_Check_Fail_If (Ctx, TooS, "@__ada_exc_data_error");
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (ILV.Reg) & ", " & To_String (BP) & ", " & Pir_Emit.Img (CSz) & ", align 1");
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

               procedure Check_I32_Range (Reg : String; Lo, Hi : Integer_64) is
                  LoC : constant String := Emit_Int_Const (Ctx, Lo, "i32", "clo");
                  HiC : constant String := Emit_Int_Const (Ctx, Hi, "i32", "chi");
                  B1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb1");
                  B2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cb2");
                  Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "cbd");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i32 " & Reg & ", " & LoC);
                  Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i32 " & Reg & ", " & HiC);
                  Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                  Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
               end Check_I32_Range;
            begin
               -- RM 9.6(24): Subtype checks on Year_Number, Month_Number, Day_Number, Day_Duration
               -- must raise Constraint_Error BEFORE Time_Of checks calendar validity (Time_Error).
               if Ctx.Enable_Checks then
                  Check_I32_Range (Y32, 1901, 2099);
                  Check_I32_Range (M32, 1, 12);
                  Check_I32_Range (D32, 1, 31);
                  declare
                     SMin : constant String := Emit_Int_Const (Ctx, 0, "i64", "cslo");
                     SMax : constant String := Emit_Int_Const (Ctx, 86_400_000_000_000, "i64", "cshi");
                     SB1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csb1");
                     SB2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csb2");
                     SBad : constant String := Pir_Emit.Next_Reg (Ctx.E, "csbd");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, SB1  & " = cmp_lt_s.i64 " & S64 & ", " & SMin);
                     Pir_Emit.Emit_Inst (Ctx.E, SB2  & " = cmp_gt_s.i64 " & S64 & ", " & SMax);
                     Pir_Emit.Emit_Inst (Ctx.E, SBad & " = or.i8 " & SB1 & ", " & SB2);
                     Emit_Check_Fail_If (Ctx, SBad, Constraint_Error_Tag (Ctx));
                  end;
               end if;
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
               YA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sy");
               MA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sm");
               DA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "sd");
               SA    : constant String   := Pir_Emit.Next_Reg (Ctx.E, "ss");
               Dummy : Unbounded_String;

               procedure Store_Split_Out
                 (Act_Expr  : Node_Id;
                  Tmp_Ptr   : String;
                  Src_Ada_T : Node_Id;
                  Src_Pir   : String;
                  Src_Aln   : Natural)
               is
                  Inner_Act  : Node_Id;
                  Conv_Chain : Node_Vecs.Vector;
                  LV         : Expr_Val;
                  LTI        : Type_Info;
                  LPir       : Unbounded_String;
                  Raw        : constant String := Pir_Emit.Next_Reg (Ctx.E, "spv");
                  Cur_Reg    : Unbounded_String := To_Unbounded_String (Raw);
                  Cur_Pir    : Unbounded_String := To_Unbounded_String (Src_Pir);
                  Cur_Type   : Node_Id := Src_Ada_T;
               begin
                  Peel_View_Conversions (Act_Expr, Inner_Act, Conv_Chain);
                  LV   := Emit_LValue (Ctx, Inner_Act);
                  LTI  := Get_Type_Info (Ctx, LV.Ada_Type);
                  LPir := LTI.Pir_Type;
                  Pir_Emit.Emit_Inst (Ctx.E, Raw & " = load." & Src_Pir & " " & Tmp_Ptr & ", align " & Pir_Emit.Img (Src_Aln));
                  -- Walk peeled view conversion layers from formal parameter down to actual lvalue
                  for CIdx in 1 .. Natural (Conv_Chain.Length) loop
                     declare
                        CT  : constant Node_Id := Conv_Chain.Element (CIdx);
                        CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                     begin
                        Cur_Reg := To_Unbounded_String
                          (Emit_Typed_Scalar_Convert
                             (Ctx      => Ctx,
                              Val_Reg  => To_String (Cur_Reg),
                              Src_Type => Cur_Type,
                              Src_Pir  => To_String (Cur_Pir),
                              Dst_Type => CT,
                              Dst_Pir  => To_String (CTI.Pir_Type)));
                        Cur_Pir  := CTI.Pir_Type;
                        Cur_Type := CT;
                     end;
                  end loop;
                  if Node_Valid (LV.Ada_Type) then
                     Cur_Reg := To_Unbounded_String
                       (Emit_Typed_Scalar_Convert
                          (Ctx      => Ctx,
                           Val_Reg  => To_String (Cur_Reg),
                           Src_Type => Cur_Type,
                           Src_Pir  => To_String (Cur_Pir),
                           Dst_Type => LV.Ada_Type,
                           Dst_Pir  => To_String (LPir)));
                  elsif To_String (Cur_Pir) /= To_String (LPir) then
                     Cur_Reg := To_Unbounded_String
                       (Emit_Int_Convert (Ctx, To_String (Cur_Reg), To_String (Cur_Pir), To_String (LPir), LTI.Is_Unsigned));
                  end if;
                  Emit_Store_Scalar_To_LValue
                    (Ctx           => Ctx,
                     Dst_Addr      => To_String (LV.Reg),
                     Dst_Pir       => To_String (LPir),
                     Dst_Aln       => Natural'Max (1, Natural'Min (Natural'Max (1, LV.Align), Natural'Max (1, LTI.Align))),
                     Val_Reg       => To_String (Cur_Reg),
                     Is_Bitfield   => LV.Is_Bitfield,
                     Bit_Off       => LV.Bit_Off,
                     Bit_Size      => LV.Bit_Size,
                     Span_Bytes    => LV.Field_Span_Bytes,
                     Is_Bit_Packed => LV.Is_Bit_Packed,
                     Bit_Idx_Reg   => To_String (LV.Bit_Idx_Reg));
               end Store_Split_Out;
               Int_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Integer_Decl else Nil_Node_Id);
               Dur_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Duration_Decl else Nil_Node_Id);
            begin
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, YA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, MA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, DA & " = alloca i32, align 4");
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, SA & " = alloca i64, align 8");
               Emit_Call_Or_Invoke
                 (Ctx, "@__ada_cal_split",
                  To_String (DtV.Reg) & ", " & YA & ", " & MA & ", " & DA & ", " & SA,
                  "void", Dummy);
               Store_Split_Out (Y_Act, YA, Int_T, "i32", 4);
               Store_Split_Out (M_Act, MA, Int_T, "i32", 4);
               Store_Split_Out (D_Act, DA, Int_T, "i32", 4);
               Store_Split_Out (S_Act, SA, Dur_T, "i64", 8);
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

               procedure Check_Dur_Range (Val64 : String; Dur_T : Node_Id; Err_Tag : String) is
                  BTy, LoR, HiR : Unbounded_String;
                  Lo64, Hi64    : Unbounded_String;
                  B1            : constant String := Pir_Emit.Next_Reg (Ctx.E, "cdb1");
                  B2            : constant String := Pir_Emit.Next_Reg (Ctx.E, "cdb2");
                  Bad           : constant String := Pir_Emit.Next_Reg (Ctx.E, "cdbd");
               begin
                  if Node_Valid (Dur_T) then
                     Emit_Type_Bounds (Ctx, Dur_T, BTy, LoR, HiR);
                     Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LoR), To_String (BTy), False));
                     Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (HiR), To_String (BTy), False));
                  else
                     Lo64 := To_Unbounded_String (Emit_Int_Const (Ctx, -86_400_000_000_000, "i64", "cdlo"));
                     Hi64 := To_Unbounded_String (Emit_Int_Const (Ctx,  86_400_000_000_000, "i64", "cdhi"));
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Val64 & ", " & To_String (Lo64));
                  Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Val64 & ", " & To_String (Hi64));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                  Emit_Check_Fail_If (Ctx, Bad, Err_Tag);
               end Check_Dur_Range;

               procedure Check_Time_Range (Val64 : String) is
                  TMin : constant String := Emit_Int_Const (Ctx, 0, "i64", "ctlo");
                  -- 72684 days (1901..2099 inclusive, 49 leap years) * 86_400_000_000_000 ns/day
                  TMax : constant String := Emit_Int_Const (Ctx, 6_279_897_600_000_000_000, "i64", "cthi");
                  B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctb1");
                  B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctb2");
                  Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctbd");
               begin
                  Pir_Emit.Add_Data_Decl
                    (Ctx.E, "@__ada_exc_time_error", "extern @__ada_exc_time_error = data [1 x i8]");
                  Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Val64 & ", " & TMin);
                  Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_ge_s.i64 " & Val64 & ", " & TMax);
                  Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                  Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_time_error");
               end Check_Time_Range;
            begin
               if Is_D1 then
                  L64 := To_Unbounded_String (Emit_Duration_Ns (Ctx, AE1));
                  if Ctx.Enable_Checks then
                     Check_Dur_Range (To_String (L64), FP1.Param_Type, Constraint_Error_Tag (Ctx));
                  end if;
               else
                  declare
                     L_V : constant Expr_Val := Emit_Expr (Ctx, AE1);
                  begin
                     L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (L_V.Reg), To_String (L_V.Pir_Type), False));
                  end;
               end if;
               if Is_D2 then
                  R64 := To_Unbounded_String (Emit_Duration_Ns (Ctx, AE2));
                  if Ctx.Enable_Checks then
                     Check_Dur_Range (To_String (R64), FP2.Param_Type, Constraint_Error_Tag (Ctx));
                  end if;
               else
                  declare
                     R_V : constant Expr_Val := Emit_Expr (Ctx, AE2);
                  begin
                     R64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (R_V.Reg), To_String (R_V.Pir_Type), False));
                  end;
               end if;
               if Subp_Low = """+""" then
                  Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = add.i64 " & To_String (L64) & ", " & To_String (R64));
                  Check_Time_Range (Out_R);
                  Res.Kind := EK_Scalar; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i64"); Res.Align := 8;
               elsif Subp_Low = """-""" then
                  Pir_Emit.Emit_Inst (Ctx.E, Out_R & " = sub.i64 " & To_String (L64) & ", " & To_String (R64));
                  if not Is_D1 and then not Is_D2 then
                     -- RM 9.6(26): Time - Time raises Time_Error if result not in Duration'Range
                     Pir_Emit.Add_Data_Decl
                       (Ctx.E, "@__ada_exc_time_error", "extern @__ada_exc_time_error = data [1 x i8]");
                     Check_Dur_Range (Out_R, Ret_T, "@__ada_exc_time_error");
                  else
                     Check_Time_Range (Out_R);
                  end if;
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
                  Fn : constant String :=
                    (if Subp_Low = "sin" then "@__ada_f64_sin"
                     elsif Subp_Low = "cos" then "@__ada_f64_cos"
                     else "@__ada_f64_tan");
               begin
                  if Natural (Formals.Length) >= 2 and then Node_Valid (Effective_Actual (Formals.Element (2))) then
                     -- RM A.5.1(22-30): exact reduction via IEEE remainder(X, Cycle)
                     -- so integer multiples of Cycle/4 produce exact prescribed values
                     -- (0.0, +1.0, -1.0) or raise Constraint_Error at poles.
                     declare
                        A2      : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                        C64     : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (A2.Reg), A2.Ada_Type, To_String (A2.Pir_Type), Nil_Node_Id, "f64", False);
                        Rem_V   : Unbounded_String;
                        Abs_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyar");
                        Half_F  : constant String := Emit_Float_Const (Ctx, 0.5, "f64", "cyhf");
                        Qtr_F   : constant String := Emit_Float_Const (Ctx, 0.25, "f64", "cyqf");
                        Neg1_F  : constant String := Emit_Float_Const (Ctx, -1.0, "f64", "cyn1");
                        H_Cyc   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyh");
                        Q_Cyc   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyq");
                        NQ_Cyc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cynq");
                        Slot    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyres");
                        L_ChkH  : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_chkh");
                        L_ChkQ  : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_chkq");
                        L_ChkNQ : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_chknq");
                        L_Zero  : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_z");
                        L_Half  : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_h");
                        L_PQ    : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_pq");
                        L_NQ    : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_nq");
                        L_Gen   : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_gen");
                        L_Done  : constant String := Pir_Emit.Next_Label (Ctx.E, "cy_done");
                        Is_Z    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyiz");
                        Is_H    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyih");
                        Is_PQ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyipq");
                        Is_NQ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyinq");
                        Res_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cyv");
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, Slot & " = alloca f64, align 8");
                        Check_Cycle (C64);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_f64_remainder", X64 & ", " & C64, "f64", Rem_V, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, Abs_R  & " = fabs.f64 " & To_String (Rem_V));
                        Pir_Emit.Emit_Inst (Ctx.E, H_Cyc  & " = fmul.f64 " & C64 & ", " & Half_F);
                        Pir_Emit.Emit_Inst (Ctx.E, Q_Cyc  & " = fmul.f64 " & C64 & ", " & Qtr_F);
                        Pir_Emit.Emit_Inst (Ctx.E, NQ_Cyc & " = fneg.f64 " & Q_Cyc);

                        Pir_Emit.Emit_Inst (Ctx.E, Is_Z & " = fcmp_oeq.f64 " & To_String (Rem_V) & ", " & Z_F);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Z & ", " & L_Zero & ", " & L_ChkH);

                        Pir_Emit.Emit_Label (Ctx.E, L_Zero);
                        if Subp_Low = "cot" then
                           Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                        elsif Subp_Low = "cos" then
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & One_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        else
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Z_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        end if;

                        Pir_Emit.Emit_Label (Ctx.E, L_ChkH);
                        Pir_Emit.Emit_Inst (Ctx.E, Is_H & " = fcmp_oeq.f64 " & Abs_R & ", " & H_Cyc);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Is_H & ", " & L_Half & ", " & L_ChkQ);

                        Pir_Emit.Emit_Label (Ctx.E, L_Half);
                        if Subp_Low = "cot" then
                           Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                        elsif Subp_Low = "cos" then
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Neg1_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        else
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Z_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        end if;

                        Pir_Emit.Emit_Label (Ctx.E, L_ChkQ);
                        Pir_Emit.Emit_Inst (Ctx.E, Is_PQ & " = fcmp_oeq.f64 " & To_String (Rem_V) & ", " & Q_Cyc);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Is_PQ & ", " & L_PQ & ", " & L_ChkNQ);

                        Pir_Emit.Emit_Label (Ctx.E, L_PQ);
                        if Subp_Low = "tan" then
                           Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                        elsif Subp_Low = "sin" then
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & One_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        else
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Z_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        end if;

                        Pir_Emit.Emit_Label (Ctx.E, L_ChkNQ);
                        Pir_Emit.Emit_Inst (Ctx.E, Is_NQ & " = fcmp_oeq.f64 " & To_String (Rem_V) & ", " & NQ_Cyc);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Is_NQ & ", " & L_NQ & ", " & L_Gen);

                        Pir_Emit.Emit_Label (Ctx.E, L_NQ);
                        if Subp_Low = "tan" then
                           Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                        elsif Subp_Low = "sin" then
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Neg1_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        else
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & Z_F & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        end if;

                        Pir_Emit.Emit_Label (Ctx.E, L_Gen);
                        declare
                           M  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cy");
                           D  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cd");
                           GV : Unbounded_String;
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, M & " = fmul.f64 " & To_String (Rem_V) & ", " & TwoP);
                           Pir_Emit.Emit_Inst (Ctx.E, D & " = fdiv.f64 " & M & ", " & C64);
                           if Subp_Low = "cot" then
                              declare
                                 TV  : Unbounded_String;
                                 CZ  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctz");
                                 Inv : constant String := Pir_Emit.Next_Reg (Ctx.E, "cti");
                              begin
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_f64_tan", D, "f64", TV, Nounwind => True);
                                 Pir_Emit.Emit_Inst (Ctx.E, CZ & " = fcmp_oeq.f64 " & To_String (TV) & ", " & Z_F);
                                 Emit_Check_Fail_If (Ctx, CZ, Constraint_Error_Tag (Ctx));
                                 Pir_Emit.Emit_Inst (Ctx.E, Inv & " = fdiv.f64 " & One_F & ", " & To_String (TV));
                                 GV := To_Unbounded_String (Inv);
                              end;
                           else
                              Emit_Call_Or_Invoke (Ctx, Fn, D, "f64", GV, Nounwind => True);
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, "store.f64 " & To_String (GV) & ", " & Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & L_Done);
                        end;

                        Pir_Emit.Emit_Label (Ctx.E, L_Done);
                        Pir_Emit.Emit_Inst (Ctx.E, Res_R & " = load.f64 " & Slot & ", align 8");
                        Out64 := To_Unbounded_String (Res_R);
                     end;
                  elsif Subp_Low = "cot" then
                     declare
                        TV  : Unbounded_String;
                        IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "ctz");
                        Inv : constant String := Pir_Emit.Next_Reg (Ctx.E, "cti");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_f64_tan", X64, "f64", TV, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = fcmp_oeq.f64 " & To_String (TV) & ", " & Z_F);
                        Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                        Pir_Emit.Emit_Inst (Ctx.E, Inv & " = fdiv.f64 " & One_F & ", " & To_String (TV));
                        Out64 := To_Unbounded_String (Inv);
                     end;
                  else
                     Emit_Call_Or_Invoke (Ctx, Fn, X64, "f64", Out64, Nounwind => True);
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
                  ThV : Unbounded_String;
                  Q   : constant String := Pir_Emit.Next_Reg (Ctx.E, "chq");
               begin
                  -- RM A.5.1: Coth(X) = 1.0 / Tanh(X); avoids cosh/sinh overflow for large |X|.
                  Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = fcmp_oeq.f64 " & X64 & ", " & Z_F);
                  Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_tanh", X64, "f64", ThV, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, Q & " = fdiv.f64 " & One_F & ", " & To_String (ThV));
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
            elsif Subp_Low = "image" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  Buf  : Unbounded_String;
                  P0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ris0");
                  P1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ris1");
                  V0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "riv0");
                  V1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "riv1");
                  Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "ri_lp");
                  Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "ri_bd");
                  Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "ri_dn");
                  Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rii");
                  Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ric");
                  IsHi : constant String := Pir_Emit.Next_Reg (Ctx.E, "rih");
                  W    : constant String := Pir_Emit.Next_Reg (Ctx.E, "riw");
                  NibI : constant String := Pir_Emit.Next_Reg (Ctx.E, "rini");
                  Sh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rish");
                  ShV  : constant String := Pir_Emit.Next_Reg (Ctx.E, "risv");
                  Nib  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rinb");
                  Nib8 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rin8");
                  Lt10 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rilt");
                  C0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ric0");
                  CA   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rica");
                  Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rich");
                  DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ridp");
                  Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rinx");
                  L32  : constant String := Emit_Int_Const (Ctx, 32, "i32", "ril");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "32, 1", "ptr", Buf, Nounwind => True);
                  Pir_Emit.Emit_Inst (Ctx.E, P0 & " = ptr_add.i64 " & To_String (SV.Reg) & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & To_String (SV.Reg) & ", 8");
                  Pir_Emit.Emit_Inst (Ctx.E, V0 & " = load.i64 " & P0 & ", align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, V1 & " = load.i64 " & P1 & ", align 8");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", 32");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, IsHi & " = cmp_ge_s.i64 " & Idx & ", 16");
                  Pir_Emit.Emit_Inst (Ctx.E, W & " = select.i64 " & IsHi & ", " & V1 & ", " & V0);
                  Pir_Emit.Emit_Inst (Ctx.E, NibI & " = and.i64 " & Idx & ", 15");
                  Pir_Emit.Emit_Inst (Ctx.E, Sh & " = shl.i64 " & NibI & ", 2");
                  Pir_Emit.Emit_Inst (Ctx.E, ShV & " = shr.i64 " & W & ", " & Sh);
                  Pir_Emit.Emit_Inst (Ctx.E, Nib & " = and.i64 " & ShV & ", 15");
                  Pir_Emit.Emit_Inst (Ctx.E, Nib8 & " = trunc.i8 " & Nib);
                  Pir_Emit.Emit_Inst (Ctx.E, Lt10 & " = cmp_lt_u.i8 " & Nib8 & ", 10");
                  Pir_Emit.Emit_Inst (Ctx.E, C0 & " = add.i8 " & Nib8 & ", 48");
                  Pir_Emit.Emit_Inst (Ctx.E, CA & " = add.i8 " & Nib8 & ", 55");
                  Pir_Emit.Emit_Inst (Ctx.E, Ch & " = select.i8 " & Lt10 & ", " & C0 & ", " & CA);
                  Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (Buf) & ", " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Ch & ", " & DP & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn);
                  return Make_Str_Slice (Ctx, To_String (Buf), L32);
               end;
            elsif Subp_Low = "value" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  SP, SL : Unbounded_String;
                  BadL : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvbl");
                  OutS : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvst");
                  Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "rv_lp");
                  Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "rv_bd");
                  Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "rv_dn");
                  Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvi");
                  A0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rva0");
                  A1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rva1");
                  Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvc");
                  CP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvcp");
                  Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvch");
                  IsD1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvd1");
                  IsD2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvd2");
                  IsD  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvd");
                  IsU1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvu1");
                  IsU2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvu2");
                  IsU  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvu");
                  IsL1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvl1");
                  IsL2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvl2");
                  IsL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvl");
                  Ok1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvo1");
                  Ok   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvo");
                  BadC : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvbc");
                  VD   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvvd");
                  VU   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvvu");
                  VL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvvl");
                  N1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvn1");
                  N8   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvn8");
                  N64  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvn64");
                  NibI : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvni");
                  Sh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvsh");
                  BitV : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvbv");
                  IsHi : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvhi");
                  O0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rv0o");
                  O1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rv1o");
                  NA0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvna0");
                  NA1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvna1");
                  Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvnx");
                  F0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvf0");
                  F1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvf1");
                  P1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rvp1");
               begin
                  Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
                  Pir_Emit.Emit_Inst (Ctx.E, BadL & " = cmp_ne.i64 " & To_String (SL) & ", 32");
                  Emit_Check_Fail_If (Ctx, BadL, Constraint_Error_Tag (Ctx));
                  Pir_Emit.Emit_Entry_Alloca (Ctx.E, OutS & " = alloca.ptr 16, align 8");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0, 0, 0)");
                  Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64, " & A0 & ": i64, " & A1 & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", 32");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(" & A0 & ", " & A1 & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Bd);
                  Pir_Emit.Emit_Inst (Ctx.E, CP & " = ptr_add.i64 " & To_String (SP) & ", " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load.i8 " & CP & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, IsD1 & " = cmp_ge_u.i8 " & Ch & ", 48");
                  Pir_Emit.Emit_Inst (Ctx.E, IsD2 & " = cmp_le_u.i8 " & Ch & ", 57");
                  Pir_Emit.Emit_Inst (Ctx.E, IsD  & " = and.i8 " & IsD1 & ", " & IsD2);
                  Pir_Emit.Emit_Inst (Ctx.E, IsU1 & " = cmp_ge_u.i8 " & Ch & ", 65");
                  Pir_Emit.Emit_Inst (Ctx.E, IsU2 & " = cmp_le_u.i8 " & Ch & ", 70");
                  Pir_Emit.Emit_Inst (Ctx.E, IsU  & " = and.i8 " & IsU1 & ", " & IsU2);
                  Pir_Emit.Emit_Inst (Ctx.E, IsL1 & " = cmp_ge_u.i8 " & Ch & ", 97");
                  Pir_Emit.Emit_Inst (Ctx.E, IsL2 & " = cmp_le_u.i8 " & Ch & ", 102");
                  Pir_Emit.Emit_Inst (Ctx.E, IsL  & " = and.i8 " & IsL1 & ", " & IsL2);
                  Pir_Emit.Emit_Inst (Ctx.E, Ok1  & " = or.i8 " & IsD & ", " & IsU);
                  Pir_Emit.Emit_Inst (Ctx.E, Ok   & " = or.i8 " & Ok1 & ", " & IsL);
                  Pir_Emit.Emit_Inst (Ctx.E, BadC & " = xor.i8 " & Ok & ", 1");
                  Emit_Check_Fail_If (Ctx, BadC, Constraint_Error_Tag (Ctx));
                  Pir_Emit.Emit_Inst (Ctx.E, VD & " = sub.i8 " & Ch & ", 48");
                  Pir_Emit.Emit_Inst (Ctx.E, VU & " = sub.i8 " & Ch & ", 55");
                  Pir_Emit.Emit_Inst (Ctx.E, VL & " = sub.i8 " & Ch & ", 87");
                  Pir_Emit.Emit_Inst (Ctx.E, N1 & " = select.i8 " & IsU & ", " & VU & ", " & VL);
                  Pir_Emit.Emit_Inst (Ctx.E, N8 & " = select.i8 " & IsD & ", " & VD & ", " & N1);
                  Pir_Emit.Emit_Inst (Ctx.E, N64 & " = zext.i64 " & N8);
                  Pir_Emit.Emit_Inst (Ctx.E, NibI & " = and.i64 " & Idx & ", 15");
                  Pir_Emit.Emit_Inst (Ctx.E, Sh & " = shl.i64 " & NibI & ", 2");
                  Pir_Emit.Emit_Inst (Ctx.E, BitV & " = shl.i64 " & N64 & ", " & Sh);
                  Pir_Emit.Emit_Inst (Ctx.E, IsHi & " = cmp_ge_s.i64 " & Idx & ", 16");
                  Pir_Emit.Emit_Inst (Ctx.E, O0 & " = or.i64 " & A0 & ", " & BitV);
                  Pir_Emit.Emit_Inst (Ctx.E, O1 & " = or.i64 " & A1 & ", " & BitV);
                  Pir_Emit.Emit_Inst (Ctx.E, NA0 & " = select.i64 " & IsHi & ", " & A0 & ", " & O0);
                  Pir_Emit.Emit_Inst (Ctx.E, NA1 & " = select.i64 " & IsHi & ", " & O1 & ", " & A1);
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ", " & NA0 & ", " & NA1 & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Dn, F0 & ": i64, " & F1 & ": i64");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & F0 & ", " & OutS & ", align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, P1 & " = ptr_add.i64 " & OutS & ", 8");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & F1 & ", " & P1 & ", align 8");
                  Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 8;
                  Res.Reg := To_Unbounded_String (OutS);
                  return Res;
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
         begin
            if AV.Kind = EK_Scalar then
               declare
                  SE   : constant Node_Id :=
                    (if Subp_Low = "to_iso_646" or else Subp_Low = "to_character"
                     then Formal_By_Name (Formals, "substitute")
                     else Nil_Node_Id);
                  SubC : constant String := (if Node_Valid (SE) then To_String (Emit_Expr (Ctx, SE).Reg) else "32");
                  Op_H : Boolean := False;
                  Op_R : constant String :=
                    Emit_Char_Handling_Scalar_Op (Ctx, Subp_Low, To_String (AV.Reg), To_String (AV.Pir_Type), SubC, Op_H);
               begin
                  if Op_H then
                     Handled := True;
                     Res.Kind := EK_Scalar;
                     Res.Reg  := To_Unbounded_String (Op_R);
                     if Subp_Low = "to_wide_character" then
                        Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i16"); Res.Align := 2;
                     elsif Subp_Low = "to_lower" or else Subp_Low = "to_upper"
                       or else Subp_Low = "to_basic" or else Subp_Low = "to_character"
                     then
                        Res.Ada_Type := Char_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     elsif Subp_Low = "to_iso_646" then
                        Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     else
                        Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     end if;
                     return Res;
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
                     Op_H : Boolean := False;
                     Conv : constant String := Emit_Char_Handling_Scalar_Op (Ctx, Subp_Low, Ch, "i8", SubC, Op_H);
                     pragma Unreferenced (Op_H);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Idx);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Conv & ", " & Dst & ", align 1");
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
      -- 14. Ada.Strings.Fixed & Ada.Strings.Wide_Fixed
      -- =====================================================================
      if Pkg_Path = "ada.strings.fixed" or else Pkg_Path = "ada.strings.wide_fixed" then
         declare
            Is_Wide : constant Boolean := (Pkg_Path = "ada.strings.wide_fixed");
            CTy     : constant String  := (if Is_Wide then "i16" else "i8");
            CAl     : constant String  := (if Is_Wide then "2" else "1");
            Space_C : constant String  := (if Is_Wide then Emit_Int_Const (Ctx, 32, "i16", "wsp") else "32");

            function Eval_Drop32 (Default : String := "2") return String is
               DE : constant Node_Id := Formal_By_Name (Formals, "drop");
            begin
               if Node_Valid (DE) then
                  declare
                     DV : constant Expr_Val := Emit_Expr (Ctx, DE);
                  begin
                     return Emit_Int_Convert (Ctx, To_String (DV.Reg), To_String (DV.Pir_Type), "i32", True);
                  end;
               end if;
               return Default;
            end Eval_Drop32;

            function Eval_Just32 return String is
               JE : constant Node_Id := Formal_By_Name (Formals, "justify");
            begin
               if Node_Valid (JE) then
                  declare
                     JV : constant Expr_Val := Emit_Expr (Ctx, JE);
                  begin
                     return Emit_Int_Convert (Ctx, To_String (JV.Reg), To_String (JV.Pir_Type), "i32", True);
                  end;
               end if;
               return "0"; -- Ada.Strings.Left
            end Eval_Just32;

            function Eval_Pad return String is
               PE : constant Node_Id := Formal_By_Name (Formals, "pad");
            begin
               if Node_Valid (PE) then
                  declare
                     PV : constant Expr_Val := Emit_Expr (Ctx, PE);
                  begin
                     return Emit_Int_Convert (Ctx, To_String (PV.Reg), To_String (PV.Pir_Type), CTy, True);
                  end;
               end if;
               return Space_C;
            end Eval_Pad;
         begin
         if Subp_Low = """*""" then
            Handled := True;
            declare
               LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               RV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
               N64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), False);
               Buf : Unbounded_String;
            begin
               if RV.Kind = EK_Scalar then
                  declare
                     BN : constant String := Emit_Byte_Len (Ctx, N64, Is_Wide);
                     CV : constant String := Emit_Int_Convert (Ctx, To_String (RV.Reg), To_String (RV.Pir_Type), CTy, True);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", BN & ", " & CAl, "ptr", Buf, Nounwind => True);
                     Emit_Char_Fill (Ctx, To_String (Buf), CV, N64, Is_Wide);
                     return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, N64, "i64", "i32", False), Is_Wide);
                  end;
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
                     declare
                        SLB : constant String := Emit_Byte_Len (Ctx, To_String (SL), Is_Wide);
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Tot & " = mul.i64 " & N64 & ", " & To_String (SL));
                        declare
                           TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", TotB & ", " & CAl, "ptr", Buf, Nounwind => True);
                        end;
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                        Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                        Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & N64);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                        Pir_Emit.Emit_Label (Ctx.E, Bd);
                        Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & SLB);
                        Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Off);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (SP) & ", " & SLB & ", align " & CAl);
                        Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                        Pir_Emit.Emit_Label (Ctx.E, Dn);
                        return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, Tot, "i64", "i32", False), Is_Wide);
                     end;
                  end;
               end if;
            end;
         elsif Subp_Low = "head" or else Subp_Low = "tail" then
            Handled := True;
            declare
               SE    : constant Node_Id := Formal_By_Name (Formals, "source");
               SV    : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
               CV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "count"));
               Pad   : constant String := Eval_Pad;
               SP    : Unbounded_String;
               SL    : Unbounded_String;
               C64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), False);
               ASz   : constant String := Pir_Emit.Next_Reg (Ctx.E, "htas");
               Buf   : Unbounded_String;
               CopyL : constant String := Pir_Emit.Next_Reg (Ctx.E, "cl");
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & C64 & ", 1");
               declare
                  CB : constant String := Emit_Byte_Len (Ctx, ASz, Is_Wide);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", CB & ", " & CAl, "ptr", Buf, Nounwind => True);
                  Emit_Char_Fill (Ctx, To_String (Buf), Pad, C64, Is_Wide);
                  Pir_Emit.Emit_Inst (Ctx.E, CopyL & " = min_s.i64 " & C64 & ", " & To_String (SL));
                  declare
                     CopyB : constant String := Emit_Byte_Len (Ctx, CopyL, Is_Wide);
                  begin
                     if Subp_Low = "head" then
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (SP) & ", " & CopyB & ", align " & CAl);
                     else
                        declare
                           SOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "so");
                           DOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "do");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, SOff & " = sub.i64 " & To_String (SL) & ", " & CopyL);
                           Pir_Emit.Emit_Inst (Ctx.E, DOff & " = sub.i64 " & C64 & ", " & CopyL);
                           declare
                              SP2 : constant String := Emit_Char_Ptr (Ctx, To_String (SP), SOff, Is_Wide);
                              DP2 : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), DOff, Is_Wide);
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & SP2 & ", " & CopyB & ", align " & CAl);
                           end;
                        end;
                     end if;
                  end;
                  if Is_Func then
                     return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, C64, "i64", "i32", False), Is_Wide);
                  else
                     Emit_Fixed_Move_Core (Ctx, To_String (Buf), C64, To_String (SP), To_String (SL), "2", Eval_Just32, Pad, Is_Wide);
                     return Res;
                  end if;
               end;
            end;
         elsif Subp_Low = "trim" and then Node_Valid (Formal_By_Name (Formals, "side")) then
            Handled := True;
            declare
               SE   : constant Node_Id := Formal_By_Name (Formals, "source");
               SV   : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
               Side : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "side"));
               SP, SL, OutP, OutL : Unbounded_String;
               S32  : constant String := Emit_Int_Convert (Ctx, To_String (Side.Reg), To_String (Side.Pir_Type), "i32", True);
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Emit_Str_Trim (Ctx, To_String (SP), To_String (SL), S32, OutP, OutL, Is_Wide);
               if Is_Func then
                  return Make_Str_Slice (Ctx, To_String (OutP), Emit_Int_Convert (Ctx, To_String (OutL), "i64", "i32", False), Is_Wide);
               else
                  Emit_Fixed_Move_Core (Ctx, To_String (OutP), To_String (OutL), To_String (SP), To_String (SL), "2", Eval_Just32, Eval_Pad, Is_Wide);
                  return Res;
               end if;
            end;
         elsif Subp_Low = "trim" and then Node_Valid (Formal_By_Name (Formals, "left")) then
            Handled := True;
            declare
               SE   : constant Node_Id := Formal_By_Name (Formals, "source");
               SV   : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
               LS   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "left"));
               RS   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "right"));
               SP, SL, OutP, OutL : Unbounded_String;
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Emit_Str_Trim_Set (Ctx, To_String (SP), To_String (SL), LS, RS, OutP, OutL, Is_Wide);
               if Is_Func then
                  return Make_Str_Slice (Ctx, To_String (OutP), Emit_Int_Convert (Ctx, To_String (OutL), "i64", "i32", False), Is_Wide);
               else
                  Emit_Fixed_Move_Core (Ctx, To_String (OutP), To_String (OutL), To_String (SP), To_String (SL), "2", Eval_Just32, Eval_Pad, Is_Wide);
                  return Res;
               end if;
            end;
         elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               PV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
               GE   : constant Node_Id := Formal_By_Name (Formals, "going");
               GV   : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
               G32  : constant String :=
                 (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
               F64, L64, PP, PL : Unbounded_String;
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
               Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
               declare
                  SLen : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
                  SP_M : constant String := Emit_Apply_Str_Mapping (Ctx, Formals, To_String (SV.Reg), SLen, To_String (PL), Is_Wide);
               begin
                  Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Emit_Str_Index (Ctx, SP_M, To_String (F64), SLen, To_String (PP), To_String (PL), G32, Is_Wide));
                  return Res;
               end;
            end;
         elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "set")) then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
               TE   : constant Node_Id := Formal_By_Name (Formals, "test");
               GE   : constant Node_Id := Formal_By_Name (Formals, "going");
               TV   : constant Expr_Val := (if Node_Valid (TE) then Emit_Expr (Ctx, TE) else (others => <>));
               GV   : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
               T32  : constant String :=
                 (if Node_Valid (TE) then Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "i32", True) else "0");
               G32  : constant String :=
                 (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
               F64, L64 : Unbounded_String;
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
               declare
                  SLen : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
               begin
                  Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Emit_Str_Index_Set (Ctx, To_String (SV.Reg), To_String (F64), SLen, SetV, T32, G32, Is_Wide));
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
               declare
                  SP_M : constant String := Emit_Apply_Str_Mapping (Ctx, Formals, To_String (SP), To_String (SL), To_String (PL), Is_Wide);
               begin
                  Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Emit_Str_Count (Ctx, SP_M, To_String (SL), To_String (PP), To_String (PL), Is_Wide));
                  return Res;
               end;
            end;
         elsif Subp_Low = "count" and then Node_Valid (Formal_By_Name (Formals, "set")) then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
               SP, SL : Unbounded_String;
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
               Res.Reg := To_Unbounded_String (Emit_Str_Count_Set (Ctx, To_String (SP), To_String (SL), SetV, Is_Wide));
               return Res;
            end;
         elsif Subp_Low = "index_non_blank" then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               GE   : constant Node_Id := Formal_By_Name (Formals, "going");
               GV   : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
               G32  : constant String :=
                 (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
               F64, L64 : Unbounded_String;
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
               declare
                  SLen : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
               begin
                  Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Emit_Str_Index_Non_Blank (Ctx, To_String (SV.Reg), To_String (F64), SLen, G32, Is_Wide));
                  return Res;
               end;
            end;
         elsif Subp_Low = "find_token" then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
               TV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "test"));
               FLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "first"));
               LLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "last"));
               T32  : constant String := Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "i32", True);
               F64, L64 : Unbounded_String;
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
               declare
                  SLen : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
               begin
                  Emit_Str_Find_Token (Ctx, To_String (SV.Reg), To_String (F64), SLen, SetV, T32, FLV, LLV, Is_Wide);
                  return Res;
               end;
            end;
         elsif Subp_Low = "translate" then
            Handled := True;
            declare
               SE  : constant Node_Id := Formal_By_Name (Formals, "source");
               SV  : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
               MV  : constant Expr_Val := Emit_Char_Map_Expr (Ctx, Formal_By_Name (Formals, "mapping"), Is_Wide);
               SP, SL : Unbounded_String;
               ASz : constant String := Pir_Emit.Next_Reg (Ctx.E, "ftas");
               Buf : Unbounded_String;
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & To_String (SL) & ", 1");
               declare
                  AB  : constant String := Emit_Byte_Len (Ctx, ASz, Is_Wide);
                  SLB : constant String := Emit_Byte_Len (Ctx, To_String (SL), Is_Wide);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AB & ", " & CAl, "ptr", Buf, Nounwind => True);
                  Emit_Str_Translate_Buf (Ctx, To_String (SP), To_String (SL), MV, To_String (Buf), Is_Wide);
                  if Is_Func then
                     return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, To_String (SL), "i64", "i32", False), Is_Wide);
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (SP) & ", " & To_String (Buf) & ", " & SLB & ", align " & CAl);
                     return Res;
                  end if;
               end;
            end;
         elsif Subp_Low = "replace_slice" or else Subp_Low = "insert"
           or else Subp_Low = "overwrite" or else Subp_Low = "delete"
         then
            Handled := True;
            declare
               SE     : constant Node_Id := Formal_By_Name (Formals, "source");
               SV     : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
               F64, L64 : Unbounded_String;
               Pre64  : Unbounded_String;
               PostSt : Unbounded_String;
               ByP    : Unbounded_String := To_Unbounded_String ("null");
               ByL64  : Unbounded_String := To_Unbounded_String ("0");
               PostL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fspl");
               PostC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fspc");
               Sum1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fss1");
               Tot    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fstt");
               ASz    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsas");
               Buf    : Unbounded_String;
               H1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsh1");
               H2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsh2");
               H3     : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsh3");
               C1Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "fs1d");
               C1Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "fs1e");
               C2Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "fs2d");
               C2Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "fs2e");
               C3Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "fs3d");
               C3Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "fs3e");
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
               declare
                  SL64   : constant String := A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64));
                  SLast1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fslp");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, SLast1 & " = add.i64 " & To_String (L64) & ", 1");
                  if Subp_Low = "replace_slice" then
                     declare
                        LoV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "low"));
                        HiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "high"));
                        ByV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "by"));
                        Lo64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LoV.Reg), To_String (LoV.Pir_Type), False);
                        Hi64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (HiV.Reg), To_String (HiV.Pir_Type), False);
                        SFm1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsfm");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb2");
                        B3   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb3");
                        NonE : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsne");
                        HiO  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsho1");
                        BadH : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsbh");
                        Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsbd1");
                        Bad2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsbd2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fspr");
                        HOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsho");
                        PSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsps");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, ByV, ByP, ByL64);
                        -- RM A.4.3(70): Index_Error if Low > Source'Last + 1 or High < Source'First - 1
                        -- (or Low < Source'First, or Low <= High and High > Source'Last)
                        Pir_Emit.Emit_Inst (Ctx.E, SFm1 & " = sub.i64 " & To_String (F64) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B1   & " = cmp_lt_s.i64 " & Lo64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, B2   & " = cmp_gt_s.i64 " & Lo64 & ", " & SLast1);
                        Pir_Emit.Emit_Inst (Ctx.E, B3   & " = cmp_lt_s.i64 " & Hi64 & ", " & SFm1);
                        Pir_Emit.Emit_Inst (Ctx.E, NonE & " = cmp_le_s.i64 " & Lo64 & ", " & Hi64);
                        Pir_Emit.Emit_Inst (Ctx.E, HiO  & " = cmp_gt_s.i64 " & Hi64 & ", " & To_String (L64));
                        Pir_Emit.Emit_Inst (Ctx.E, BadH & " = and.i8 " & NonE & ", " & HiO);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = or.i8 " & B1 & ", " & B2);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = or.i8 " & Bad1 & ", " & B3);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad2 & ", " & BadH);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre  & " = sub.i64 " & Lo64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, HOff & " = sub.i64 " & Hi64 & ", " & To_String (F64));
                        declare
                           HP1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fshp");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, HP1 & " = add.i64 " & HOff & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, PSt & " = max_s.i64 " & Pre & ", " & HP1);
                        end;
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (PSt);
                     end;
                  elsif Subp_Low = "insert" then
                     declare
                        BfV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "before"));
                        NiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "new_item"));
                        Bf64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (BfV.Reg), To_String (BfV.Pir_Type), False);
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fspr");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NiV, ByP, ByL64);
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Bf64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Bf64 & ", " & SLast1);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = sub.i64 " & Bf64 & ", " & To_String (F64));
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (Pre);
                     end;
                  elsif Subp_Low = "overwrite" then
                     declare
                        PoV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "position"));
                        NiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "new_item"));
                        Po64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (PoV.Reg), To_String (PoV.Pir_Type), False);
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fspr");
                        EndP : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsep");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NiV, ByP, ByL64);
                        Pir_Emit.Emit_Inst (Ctx.E, B1   & " = cmp_lt_s.i64 " & Po64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, B2   & " = cmp_gt_s.i64 " & Po64 & ", " & SLast1);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & B1 & ", " & B2);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre  & " = sub.i64 " & Po64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, EndP & " = add.i64 " & Pre & ", " & To_String (ByL64));
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (EndP);
                     end;
                  else
                     declare
                        FrV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "from"));
                        ThV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "through"));
                        Fr64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (FrV.Reg), To_String (FrV.Pir_Type), False);
                        Th64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (ThV.Reg), To_String (ThV.Pir_Type), False);
                        Leq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsle");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb2");
                        B12  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsb12");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsbd");
                        FM1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsfm");
                        TM1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fstm");
                        TP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fstp");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fspr");
                        PSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsps");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Leq & " = cmp_le_s.i64 " & Fr64 & ", " & Th64);
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Fr64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Th64 & ", " & To_String (L64));
                        Pir_Emit.Emit_Inst (Ctx.E, B12 & " = or.i8 " & B1 & ", " & B2);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = and.i8 " & Leq & ", " & B12);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, FM1 & " = sub.i64 " & Fr64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, TM1 & " = sub.i64 " & Th64 & ", " & To_String (F64));
                        Pir_Emit.Emit_Inst (Ctx.E, TP1 & " = add.i64 " & TM1 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = select.i64 " & Leq & ", " & FM1 & ", " & SL64);
                        Pir_Emit.Emit_Inst (Ctx.E, PSt & " = select.i64 " & Leq & ", " & TP1 & ", " & SL64);
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (PSt);
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, PostL & " = sub.i64 " & SL64 & ", " & To_String (PostSt));
                  Pir_Emit.Emit_Inst (Ctx.E, PostC & " = max_s.i64 " & PostL & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, Sum1  & " = add.i64 " & To_String (Pre64) & ", " & To_String (ByL64));
                  Pir_Emit.Emit_Inst (Ctx.E, Tot   & " = add.i64 " & Sum1 & ", " & PostC);
                  Pir_Emit.Emit_Inst (Ctx.E, ASz   & " = max_s.i64 " & Tot & ", 1");
                  declare
                     AB : constant String := Emit_Byte_Len (Ctx, ASz, Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AB & ", " & CAl, "ptr", Buf, Nounwind => True);
                  end;
                  Pir_Emit.Emit_Inst (Ctx.E, H1 & " = cmp_gt_s.i64 " & To_String (Pre64) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H1 & ", " & C1Do & ", " & C1Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C1Do);
                  declare
                     B1 : constant String := Emit_Byte_Len (Ctx, To_String (Pre64), Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (SV.Reg) & ", " & B1 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C1Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C1Dn);
                  Pir_Emit.Emit_Inst (Ctx.E, H2 & " = cmp_gt_s.i64 " & To_String (ByL64) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H2 & ", " & C2Do & ", " & C2Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C2Do);
                  declare
                     P2 : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), To_String (Pre64), Is_Wide);
                     B2 : constant String := Emit_Byte_Len (Ctx, To_String (ByL64), Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & P2 & ", " & To_String (ByP) & ", " & B2 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C2Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C2Dn);
                  Pir_Emit.Emit_Inst (Ctx.E, H3 & " = cmp_gt_s.i64 " & PostC & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H3 & ", " & C3Do & ", " & C3Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C3Do);
                  declare
                     P3   : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), Sum1, Is_Wide);
                     Src3 : constant String := Emit_Char_Ptr (Ctx, To_String (SV.Reg), To_String (PostSt), Is_Wide);
                     B3   : constant String := Emit_Byte_Len (Ctx, PostC, Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & P3 & ", " & Src3 & ", " & B3 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C3Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C3Dn);
                  if Is_Func then
                     return Make_Str_Slice (Ctx, To_String (Buf), Emit_Int_Convert (Ctx, Tot, "i64", "i32", False), Is_Wide);
                  else
                     declare
                        DefD : constant String := (if Subp_Low = "overwrite" then "1" else "2");
                     begin
                        Emit_Fixed_Move_Core
                          (Ctx, To_String (Buf), Tot, To_String (SV.Reg), SL64,
                           Eval_Drop32 (DefD), Eval_Just32, Eval_Pad, Is_Wide);
                        return Res;
                     end;
                  end if;
               end;
            end;
         elsif Subp_Low = "move" then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
               TL   : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "target"));
               SP, SL, TP, TLen : Unbounded_String;
            begin
               Get_Str_Ptr_Len64 (Ctx, SV, SP, SL);
               Get_Str_Ptr_Len64 (Ctx, TL, TP, TLen);
               Emit_Fixed_Move_Core (Ctx, To_String (SP), To_String (SL), To_String (TP), To_String (TLen), Eval_Drop32, Eval_Just32, Eval_Pad, Is_Wide);
               return Res;
            end;
         end if;
         end;
      end if;

      -- =====================================================================
      -- 15. Ada.Strings.Unbounded & Ada.Strings.Wide_Unbounded
      --     (Record layout: { _tag(0), Data(8), Len(16), Cap(20) })
      -- =====================================================================
      if Pkg_Path = "ada.strings.unbounded" or else Pkg_Path = "ada.strings.wide_unbounded" then
         declare
            Is_Wide : constant Boolean := (Pkg_Path = "ada.strings.wide_unbounded");
            CTy     : constant String  := (if Is_Wide then "i16" else "i8");
            CAl     : constant String  := (if Is_Wide then "2" else "1");
            C_Aln   : constant Natural := (if Is_Wide then 2 else 1);
            C_Decl  : constant Node_Id :=
              (if Ctx.Sem /= null then
                 (if Is_Wide then Ctx.Sem.Std.Wide_Char_Decl else Char_T)
               else Char_T);
            S_Decl  : constant Node_Id :=
              (if Ctx.Sem /= null then
                 (if Is_Wide then Ctx.Sem.Std.Wide_String_Decl else Ctx.Sem.Std.String_Decl)
               else Nil_Node_Id);
            Space_C : constant String := (if Is_Wide then Emit_Int_Const (Ctx, 32, "i16", "uwsp") else "32");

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
                     CV  : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), CTy, True);
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, ChA & " = alloca " & CTy & ", align " & CAl);
                     Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & CV & ", " & ChA & ", align " & CAl);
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
            elsif Subp_Low = "to_string" or else Subp_Low = "to_wide_string" then
               Handled := True;
               declare
                  SV : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  DP : Unbounded_String;
                  LP : Unbounded_String;
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  return Make_Str_Slice (Ctx, To_String (DP), To_String (LP), Is_Wide);
               end;
            elsif Subp_Low = "to_unbounded_string" or else Subp_Low = "to_unbounded_wide_string" then
               Handled := True;
               declare
                  AE   : constant Node_Id := Effective_Actual (Formals.Element (1));
                  AV   : constant Expr_Val := Emit_Expr (Ctx, AE);
                  Mem  : Unbounded_String;
               begin
                  if AV.Kind = EK_Scalar then
                     declare
                        L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), False);
                        LB  : constant String := Emit_Byte_Len (Ctx, L64, Is_Wide);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", LB, "ptr", Mem, Nounwind => True);
                        Emit_Char_Fill (Ctx, To_String (Mem), Space_C, L64, Is_Wide);
                        return Alloc_New_US (To_String (Mem), L64);
                     end;
                  else
                     declare
                        SP, SL : Unbounded_String;
                     begin
                        Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                        declare
                           SLB : constant String := Emit_Byte_Len (Ctx, To_String (SL), Is_Wide);
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", SLB, "ptr", Mem, Nounwind => True);
                           Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (SP) & ", " & SLB & ", align " & CAl);
                           return Alloc_New_US (To_String (Mem), To_String (SL));
                        end;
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
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & OL64 & ", " & To_String (NL64));
                     declare
                        TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                        OLB  : constant String := Emit_Byte_Len (Ctx, OL64, Is_Wide);
                        NLB  : constant String := Emit_Byte_Len (Ctx, To_String (NL64), Is_Wide);
                        Dst2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ud2");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", TotB, "ptr", Mem, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (OD) & ", " & OLB & ", align " & CAl);
                        Pir_Emit.Emit_Inst (Ctx.E, Dst2 & " = ptr_add.i64 " & To_String (Mem) & ", " & OLB);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst2 & ", " & To_String (ND) & ", " & NLB & ", align " & CAl);
                     end;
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
               begin
                  Extract_US_Arg (LV, LP, LL64);
                  Extract_US_Arg (RV, RP, RL64);
                  Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & To_String (LL64) & ", " & To_String (RL64));
                  declare
                     TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                     LLB  : constant String := Emit_Byte_Len (Ctx, To_String (LL64), Is_Wide);
                     RLB  : constant String := Emit_Byte_Len (Ctx, To_String (RL64), Is_Wide);
                     Dst2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ucd2");
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", TotB, "ptr", Mem, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (LP) & ", " & LLB & ", align " & CAl);
                     Pir_Emit.Emit_Inst (Ctx.E, Dst2 & " = ptr_add.i64 " & To_String (Mem) & ", " & LLB);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst2 & ", " & To_String (RP) & ", " & RLB & ", align " & CAl);
                  end;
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
                  Res.Reg := To_Unbounded_String (Emit_Str_Compare (Ctx, To_String (LP), To_String (LL64), To_String (RP), To_String (RL64), Subp_Low, Is_Wide));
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
                  Ch   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ech");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = cmp_lt_s.i64 " & I64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = cmp_gt_s.i64 " & I64 & ", " & To_String (L64));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad1 & ", " & Bad2);
                  Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", 1");
                  declare
                     CP : constant String := Emit_Char_Ptr (Ctx, To_String (DP), Off, Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load." & CTy & " " & CP & ", align " & CAl);
                  end;
                  Res.Kind := EK_Scalar; Res.Ada_Type := C_Decl; Res.Pir_Type := To_Unbounded_String (CTy); Res.Align := C_Aln;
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
               begin
                  Load_US (To_String (SLV.Reg), DP, LP);
                  L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = cmp_lt_s.i64 " & I64 & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = cmp_gt_s.i64 " & I64 & ", " & To_String (L64));
                  Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad1 & ", " & Bad2);
                  Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                  Pir_Emit.Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", 1");
                  declare
                     CP : constant String := Emit_Char_Ptr (Ctx, To_String (DP), Off, Is_Wide);
                     CV : constant String := Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), CTy, True);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & CV & ", " & CP & ", align " & CAl);
                  end;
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
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  Len64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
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
                  declare
                     SP2 : constant String := Emit_Char_Ptr (Ctx, To_String (DP), Off, Is_Wide);
                  begin
                     Res.Kind           := EK_Slice;
                     Res.Reg            := To_Unbounded_String (SP2);
                     Res.Ada_Type       := S_Decl;
                     Res.Pir_Type       := To_Unbounded_String ("ptr");
                     Res.Align          := C_Aln;
                     Res.NDims          := 1;
                     Res.First_Regs (1) := To_Unbounded_String (L64);
                     Res.Last_Regs (1)  := To_Unbounded_String (H64);
                     return Res;
                  end;
               end;
            elsif Subp_Low = "head" or else Subp_Low = "tail" then
               Handled := True;
               declare
                  SE    : constant Node_Id := Formal_By_Name (Formals, "source");
                  CV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "count"));
                  PE    : constant Node_Id := Formal_By_Name (Formals, "pad");
                  PV    : constant Expr_Val := (if Node_Valid (PE) then Emit_Expr (Ctx, PE) else (others => <>));
                  Pad   : constant String :=
                    (if Node_Valid (PE) then Emit_Int_Convert (Ctx, To_String (PV.Reg), To_String (PV.Pir_Type), CTy, True) else Space_C);
                  C64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), False);
                  SV    : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  DP, LP : Unbounded_String;
                  Mem   : Unbounded_String;
                  CopyL : constant String := Pir_Emit.Next_Reg (Ctx.E, "uht");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                     CB   : constant String := Emit_Byte_Len (Ctx, C64, Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", CB, "ptr", Mem, Nounwind => True);
                     Emit_Char_Fill (Ctx, To_String (Mem), Pad, C64, Is_Wide);
                     Pir_Emit.Emit_Inst (Ctx.E, CopyL & " = min_s.i64 " & C64 & ", " & SL64);
                     declare
                        CopyB : constant String := Emit_Byte_Len (Ctx, CopyL, Is_Wide);
                     begin
                        if Subp_Low = "head" then
                           Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (DP) & ", " & CopyB & ", align " & CAl);
                        else
                           declare
                              SOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "uso");
                              DOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "udo");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, SOff & " = sub.i64 " & SL64 & ", " & CopyL);
                              Pir_Emit.Emit_Inst (Ctx.E, DOff & " = sub.i64 " & C64 & ", " & CopyL);
                              declare
                                 SP2 : constant String := Emit_Char_Ptr (Ctx, To_String (DP), SOff, Is_Wide);
                                 DP2 : constant String := Emit_Char_Ptr (Ctx, To_String (Mem), DOff, Is_Wide);
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & SP2 & ", " & CopyB & ", align " & CAl);
                              end;
                           end;
                        end if;
                     end;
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
            elsif Subp_Low = "free" then
               Handled := True;
               declare
                  LV    : constant Expr_Val := Emit_LValue (Ctx, Effective_Actual (Formals.Element (1)));
                  Ptr_V : constant String := Pir_Emit.Next_Reg (Ctx.E, "ufp");
                  NZ    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ufnz");
                  Do_F  : constant String := Pir_Emit.Next_Label (Ctx.E, "ufdo");
                  Done  : constant String := Pir_Emit.Next_Label (Ctx.E, "ufdn");
                  Dummy : Unbounded_String;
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
                     Emit_Str_Trim (Ctx, To_String (DP), SL64, S32, OutP, OutL, Is_Wide);
                     declare
                        OutB : constant String := Emit_Byte_Len (Ctx, To_String (OutL), Is_Wide);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", OutB, "ptr", Mem, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (OutP) & ", " & OutB & ", align " & CAl);
                     end;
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
            elsif Subp_Low = "trim" and then Node_Valid (Formal_By_Name (Formals, "left")) then
               Handled := True;
               declare
                  SE : constant Node_Id := Formal_By_Name (Formals, "source");
                  SV : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  LS : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "left"));
                  RS : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "right"));
                  DP, LP, OutP, OutL, Mem : Unbounded_String;
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Str_Trim_Set (Ctx, To_String (DP), SL64, LS, RS, OutP, OutL, Is_Wide);
                     declare
                        OutB : constant String := Emit_Byte_Len (Ctx, To_String (OutL), Is_Wide);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", OutB, "ptr", Mem, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (OutP) & ", " & OutB & ", align " & CAl);
                     end;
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
                  GV   : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
                  G32  : constant String :=
                    (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
                  DP, LP, PP, PL : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "ui1");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                     DP_M : constant String := Emit_Apply_Str_Mapping (Ctx, Formals, To_String (DP), SL64, To_String (PL), Is_Wide);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index (Ctx, DP_M, One64, SL64, To_String (PP), To_String (PL), G32, Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "set")) then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
                  TE   : constant Node_Id := Formal_By_Name (Formals, "test");
                  GE   : constant Node_Id := Formal_By_Name (Formals, "going");
                  TV   : constant Expr_Val := (if Node_Valid (TE) then Emit_Expr (Ctx, TE) else (others => <>));
                  GV   : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
                  T32  : constant String :=
                    (if Node_Valid (TE) then Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "i32", True) else "0");
                  G32  : constant String :=
                    (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
                  DP, LP : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "uis1");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index_Set (Ctx, To_String (DP), One64, SL64, SetV, T32, G32, Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "index_non_blank" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  GE   : constant Node_Id := Formal_By_Name (Formals, "going");
                  GV   : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
                  G32  : constant String :=
                    (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
                  DP, LP : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "unb1");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index_Non_Blank (Ctx, To_String (DP), One64, SL64, G32, Is_Wide));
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
                     DP_M : constant String := Emit_Apply_Str_Mapping (Ctx, Formals, To_String (DP), SL64, To_String (PL), Is_Wide);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Count (Ctx, DP_M, SL64, To_String (PP), To_String (PL), Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "count" and then Node_Valid (Formal_By_Name (Formals, "set")) then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
                  DP, LP : Unbounded_String;
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Count_Set (Ctx, To_String (DP), SL64, SetV, Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "find_token" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
                  TV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "test"));
                  FLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "first"));
                  LLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "last"));
                  T32  : constant String := Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "i32", True);
                  DP, LP : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "uft1");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Str_Find_Token (Ctx, To_String (DP), One64, SL64, SetV, T32, FLV, LLV, Is_Wide);
                     return Res;
                  end;
               end;
            elsif Subp_Low = "translate" then
               Handled := True;
               declare
                  SE  : constant Node_Id := Formal_By_Name (Formals, "source");
                  SV  : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  MV  : constant Expr_Val := Emit_Char_Map_Expr (Ctx, Formal_By_Name (Formals, "mapping"), Is_Wide);
                  DP, LP, Mem : Unbounded_String;
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                     SLB  : constant String := Emit_Byte_Len (Ctx, SL64, Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", SLB, "ptr", Mem, Nounwind => True);
                     Emit_Str_Translate_Buf (Ctx, To_String (DP), SL64, MV, To_String (Mem), Is_Wide);
                     if Is_Func then
                        return Alloc_New_US (To_String (Mem), SL64);
                     else
                        Store_US (To_String (SV.Reg), To_String (Mem), To_String (LP), To_String (LP));
                        return Res;
                     end if;
                  end;
               end;
            elsif Subp_Low = """*""" then
               Handled := True;
               declare
                  NV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  RV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
                  N64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (NV.Reg), To_String (NV.Pir_Type), False);
                  RP, RL64, Mem : Unbounded_String;
                  Tot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "urt");
                  Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "ur_lp");
                  Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "ur_bd");
                  Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "ur_dn");
                  Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uri");
                  Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "urc");
                  Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uro");
                  Dst  : constant String := Pir_Emit.Next_Reg (Ctx.E, "urd");
                  Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "urn");
               begin
                  Extract_US_Arg (RV, RP, RL64);
                  Pir_Emit.Emit_Inst (Ctx.E, Tot & " = mul.i64 " & N64 & ", " & To_String (RL64));
                  declare
                     TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                     RLB  : constant String := Emit_Byte_Len (Ctx, To_String (RL64), Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", TotB, "ptr", Mem, Nounwind => True);
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                     Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                     Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & N64);
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                     Pir_Emit.Emit_Label (Ctx.E, Bd);
                     Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & RLB);
                     Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Mem) & ", " & Off);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (RP) & ", " & RLB & ", align " & CAl);
                     Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                     Pir_Emit.Emit_Label (Ctx.E, Dn);
                  end;
                  return Alloc_New_US (To_String (Mem), Tot);
               end;
            elsif Subp_Low = "replace_slice" or else Subp_Low = "insert"
              or else Subp_Low = "overwrite" or else Subp_Low = "delete"
            then
               Handled := True;
               declare
                  SE     : constant Node_Id := Formal_By_Name (Formals, "source");
                  SV     : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  DP, LP : Unbounded_String;
                  SL64   : Unbounded_String;
                  Pre64  : Unbounded_String;
                  PostSt : Unbounded_String;
                  ByP    : Unbounded_String := To_Unbounded_String ("null");
                  ByL64  : Unbounded_String := To_Unbounded_String ("0");
                  PostL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uspl");
                  PostC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uspc");
                  Sum1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "uss1");
                  Tot    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ustt");
                  Mem    : Unbounded_String;
                  H1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ush1");
                  H2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ush2");
                  H3     : constant String := Pir_Emit.Next_Reg (Ctx.E, "ush3");
                  C1Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "us1d");
                  C1Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "us1e");
                  C2Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "us2d");
                  C2Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "us2e");
                  C3Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "us3d");
                  C3Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "us3e");
               begin
                  Load_US (To_String (SV.Reg), DP, LP);
                  SL64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
                  if Subp_Low = "replace_slice" then
                     declare
                        LoV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "low"));
                        HiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "high"));
                        ByV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "by"));
                        Lo64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LoV.Reg), To_String (LoV.Pir_Type), False);
                        Hi64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (HiV.Reg), To_String (HiV.Pir_Type), False);
                        LP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uslp");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb2");
                        B4   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb4");
                        NonE : constant String := Pir_Emit.Next_Reg (Ctx.E, "usne");
                        B3   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb3");
                        BadH : constant String := Pir_Emit.Next_Reg (Ctx.E, "usbh");
                        Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "usbd1");
                        Bad2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "usbd2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uspr");
                        PSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usps");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, ByV, ByP, ByL64);
                        -- RM A.4.5(54): Index_Error if Low > Length(Source) + 1 or High < 0
                        -- (or Low < 1, or Low <= High and High > Length(Source))
                        Pir_Emit.Emit_Inst (Ctx.E, LP1  & " = add.i64 " & To_String (SL64) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B1   & " = cmp_lt_s.i64 " & Lo64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2   & " = cmp_gt_s.i64 " & Lo64 & ", " & LP1);
                        Pir_Emit.Emit_Inst (Ctx.E, B4   & " = cmp_lt_s.i64 " & Hi64 & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, NonE & " = cmp_le_s.i64 " & Lo64 & ", " & Hi64);
                        Pir_Emit.Emit_Inst (Ctx.E, B3   & " = cmp_gt_s.i64 " & Hi64 & ", " & To_String (SL64));
                        Pir_Emit.Emit_Inst (Ctx.E, BadH & " = and.i8 " & NonE & ", " & B3);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = or.i8 " & B1 & ", " & B2);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = or.i8 " & Bad1 & ", " & B4);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad2 & ", " & BadH);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = sub.i64 " & Lo64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, PSt & " = max_s.i64 " & Pre & ", " & Hi64);
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (PSt);
                     end;
                  elsif Subp_Low = "insert" then
                     declare
                        BfV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "before"));
                        NiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "new_item"));
                        Bf64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (BfV.Reg), To_String (BfV.Pir_Type), False);
                        LP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uslp");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uspr");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NiV, ByP, ByL64);
                        Pir_Emit.Emit_Inst (Ctx.E, LP1 & " = add.i64 " & To_String (SL64) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Bf64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Bf64 & ", " & LP1);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = sub.i64 " & Bf64 & ", 1");
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (Pre);
                     end;
                  elsif Subp_Low = "overwrite" then
                     declare
                        PoV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "position"));
                        NiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "new_item"));
                        Po64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (PoV.Reg), To_String (PoV.Pir_Type), False);
                        LP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uslp");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uspr");
                        EndP : constant String := Pir_Emit.Next_Reg (Ctx.E, "usep");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NiV, ByP, ByL64);
                        Pir_Emit.Emit_Inst (Ctx.E, LP1 & " = add.i64 " & To_String (SL64) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Po64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Po64 & ", " & LP1);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre  & " = sub.i64 " & Po64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, EndP & " = add.i64 " & Pre & ", " & To_String (ByL64));
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (EndP);
                     end;
                  else
                     declare
                        FrV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "from"));
                        ThV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "through"));
                        Fr64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (FrV.Reg), To_String (FrV.Pir_Type), False);
                        Th64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (ThV.Reg), To_String (ThV.Pir_Type), False);
                        Leq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usle");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb2");
                        B12  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usb12");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usbd");
                        FM1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usfm");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "uspr");
                        PSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "usps");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Leq & " = cmp_le_s.i64 " & Fr64 & ", " & Th64);
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Fr64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Th64 & ", " & To_String (SL64));
                        Pir_Emit.Emit_Inst (Ctx.E, B12 & " = or.i8 " & B1 & ", " & B2);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = and.i8 " & Leq & ", " & B12);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, FM1 & " = sub.i64 " & Fr64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = select.i64 " & Leq & ", " & FM1 & ", " & To_String (SL64));
                        Pir_Emit.Emit_Inst (Ctx.E, PSt & " = select.i64 " & Leq & ", " & Th64 & ", " & To_String (SL64));
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (PSt);
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, PostL & " = sub.i64 " & To_String (SL64) & ", " & To_String (PostSt));
                  Pir_Emit.Emit_Inst (Ctx.E, PostC & " = max_s.i64 " & PostL & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, Sum1  & " = add.i64 " & To_String (Pre64) & ", " & To_String (ByL64));
                  Pir_Emit.Emit_Inst (Ctx.E, Tot   & " = add.i64 " & Sum1 & ", " & PostC);
                  declare
                     TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", TotB, "ptr", Mem, Nounwind => True);
                  end;
                  Pir_Emit.Emit_Inst (Ctx.E, H1 & " = cmp_gt_s.i64 " & To_String (Pre64) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H1 & ", " & C1Do & ", " & C1Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C1Do);
                  declare
                     B1 : constant String := Emit_Byte_Len (Ctx, To_String (Pre64), Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Mem) & ", " & To_String (DP) & ", " & B1 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C1Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C1Dn);
                  Pir_Emit.Emit_Inst (Ctx.E, H2 & " = cmp_gt_s.i64 " & To_String (ByL64) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H2 & ", " & C2Do & ", " & C2Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C2Do);
                  declare
                     B2 : constant String := Emit_Byte_Len (Ctx, To_String (ByL64), Is_Wide);
                     P2 : constant String := Emit_Char_Ptr (Ctx, To_String (Mem), To_String (Pre64), Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & P2 & ", " & To_String (ByP) & ", " & B2 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C2Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C2Dn);
                  Pir_Emit.Emit_Inst (Ctx.E, H3 & " = cmp_gt_s.i64 " & PostC & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H3 & ", " & C3Do & ", " & C3Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C3Do);
                  declare
                     P3   : constant String := Emit_Char_Ptr (Ctx, To_String (Mem), Sum1, Is_Wide);
                     Src3 : constant String := Emit_Char_Ptr (Ctx, To_String (DP), To_String (PostSt), Is_Wide);
                     B3   : constant String := Emit_Byte_Len (Ctx, PostC, Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & P3 & ", " & Src3 & ", " & B3 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C3Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C3Dn);
                  if Is_Func then
                     return Alloc_New_US (To_String (Mem), Tot);
                  else
                     declare
                        T32 : constant String := Emit_Int_Convert (Ctx, Tot, "i64", "i32", False);
                     begin
                        Store_US (To_String (SV.Reg), To_String (Mem), T32, T32);
                        return Res;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 15b. Ada.Strings.Bounded & Ada.Strings.Wide_Bounded Generic_Bounded_Length
      --      ({ Len: i32 @0, Data: [Max x i8/i16] @4 })
      -- =====================================================================
      if Pkg_Path = "ada.strings.bounded.generic_bounded_length"
        or else Pkg_Path = "ada.strings.wide_bounded.generic_bounded_length"
      then
         declare
            Is_Wide : constant Boolean := (Pkg_Path = "ada.strings.wide_bounded.generic_bounded_length");
            CTy     : constant String  := (if Is_Wide then "i16" else "i8");
            CAl     : constant String  := (if Is_Wide then "2" else "1");
            C_Aln   : constant Natural := (if Is_Wide then 2 else 1);
            ESz     : constant Natural := (if Is_Wide then 2 else 1);
            C_Decl  : constant Node_Id :=
              (if Ctx.Sem /= null then
                 (if Is_Wide then Ctx.Sem.Std.Wide_Char_Decl else Char_T)
               else Char_T);
            S_Decl  : constant Node_Id :=
              (if Ctx.Sem /= null then
                 (if Is_Wide then Ctx.Sem.Std.Wide_String_Decl else Ctx.Sem.Std.String_Decl)
               else Nil_Node_Id);
            Space_C : constant String := (if Is_Wide then Emit_Int_Const (Ctx, 32, "i16", "bwsp") else "32");

            function BS_Max_Len (T : Node_Id) return Natural is
               TI    : constant Type_Info := Get_Type_Info (Ctx, T);
               FullT : constant Node_Id :=
                 (if Node_Valid (T) then Full_Type_Decl (Base_Type_Decl (T)) else Nil_Node_Id);
            begin
               if Node_Valid (FullT) and then Node_Valid (Get_Node (FullT).C2) then
                  declare
                     TDef : constant Node_Id := Get_Node (FullT).C2;
                     RDef : constant Node_Id := Get_Node (TDef).C1;
                  begin
                     if Node_Valid (RDef) and then List_Length (Get_Node (RDef).L1) >= 2 then
                        declare
                           Comp : constant Node_Id := List_Item (Get_Node (RDef).L1, 2);
                           CDef : constant Node_Id := Get_Node (Comp).C1;
                           SubI : constant Node_Id := (if Node_Valid (CDef) then Get_Node (CDef).C1 else Nil_Node_Id);
                           CT   : constant Node_Id :=
                             (if Node_Valid (Get_Node (Comp).Sem_Type) then Get_Node (Comp).Sem_Type
                              elsif Node_Valid (SubI) then Resolve_Type_Mark (Get_Node (SubI).C1)
                              else Nil_Node_Id);
                           CTI  : constant Type_Info := (if Node_Valid (CT) then Get_Type_Info (Ctx, CT) else (others => <>));
                        begin
                           if CTI.NDims >= 1 and then CTI.Dims (1).Is_Static and then CTI.Dims (1).Last >= 0 then
                              return Natural (CTI.Dims (1).Last);
                           end if;
                        end;
                     end if;
                  end;
               end if;
               return (Natural'Max (4, TI.Byte_Size) - 4) / ESz;
            end BS_Max_Len;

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
                     CV  : constant String := Emit_Int_Convert (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), CTy, True);
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, ChA & " = alloca " & CTy & ", align " & CAl);
                     Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & CV & ", " & ChA & ", align " & CAl);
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
               declare
                  SP2   : constant String := Emit_Char_Ptr (Ctx, Src_P, SOff, Is_Wide);
                  CopyB : constant String := Emit_Byte_Len (Ctx, CopyL, Is_Wide);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, DP    & " = ptr_add.i64 " & Dst_Ptr & ", 4");
                  Pir_Emit.Emit_Inst (Ctx.E, CL32  & " = trunc.i32 " & CopyL);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i32 " & CL32 & ", " & Dst_Ptr & ", align 4");
                  Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP & ", " & SP2 & ", " & CopyB & ", align " & CAl);
               end;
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
               Out_Max := BS_Max_Len (Ret_T);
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
            elsif Subp_Low = "to_string" or else Subp_Low = "to_wide_string" then
               Handled := True;
               declare
                  SV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
                  DP, LP, Buf : Unbounded_String;
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                     LB  : constant String := Emit_Byte_Len (Ctx, L64, Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", LB & ", " & CAl, "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (DP) & ", " & LB & ", align " & CAl);
                     return Make_Str_Slice (Ctx, To_String (Buf), To_String (LP), Is_Wide);
                  end;
               end;
            elsif Subp_Low = "to_bounded_string" or else Subp_Low = "to_bounded_wide_string" then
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
               begin
                  Extract_BS_Arg (LV, LP, LL64);
                  Extract_BS_Arg (RV, RP, RL64);
                  Pir_Emit.Emit_Inst (Ctx.E, Tot & " = add.i64 " & To_String (LL64) & ", " & To_String (RL64));
                  declare
                     TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                     LLB  : constant String := Emit_Byte_Len (Ctx, To_String (LL64), Is_Wide);
                     RLB  : constant String := Emit_Byte_Len (Ctx, To_String (RL64), Is_Wide);
                     Dst2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsd2");
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", TotB & ", " & CAl, "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (LP) & ", " & LLB & ", align " & CAl);
                     Pir_Emit.Emit_Inst (Ctx.E, Dst2 & " = ptr_add.i64 " & To_String (Buf) & ", " & LLB);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst2 & ", " & To_String (RP) & ", " & RLB & ", align " & CAl);
                  end;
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
                     Store_BS_With_Drop (To_String (LV.Reg), BS_Max_Len (LV.Ada_Type), To_String (Buf), Tot, D32);
                     return Res;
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
                  Res.Reg := To_Unbounded_String (Emit_Str_Compare (Ctx, To_String (LP), To_String (LL64), To_String (RP), To_String (RL64), Subp_Low, Is_Wide));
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
                     declare
                        CP : constant String := Emit_Char_Ptr (Ctx, To_String (DP), Off, Is_Wide);
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load." & CTy & " " & CP & ", align " & CAl);
                     end;
                     Res.Kind := EK_Scalar; Res.Ada_Type := C_Decl; Res.Pir_Type := To_Unbounded_String (CTy); Res.Align := C_Aln;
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
                     declare
                        CP : constant String := Emit_Char_Ptr (Ctx, To_String (DP), Off, Is_Wide);
                        CV : constant String := Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), CTy, True);
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & CV & ", " & CP & ", align " & CAl);
                     end;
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
                     declare
                        SP2 : constant String := Emit_Char_Ptr (Ctx, To_String (DP), Off, Is_Wide);
                        SLB : constant String := Emit_Byte_Len (Ctx, SLen, Is_Wide);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", SLB & ", " & CAl, "ptr", Buf, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & SP2 & ", " & SLB & ", align " & CAl);
                     end;
                     Res.Kind := EK_Slice; Res.Reg := Buf; Res.Ada_Type := S_Decl;
                     Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := C_Aln; Res.NDims := 1;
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
                  PV   : constant Expr_Val := (if Node_Valid (PE) then Emit_Expr (Ctx, PE) else (others => <>));
                  Pad  : constant String :=
                    (if Node_Valid (PE) then Emit_Int_Convert (Ctx, To_String (PV.Reg), To_String (PV.Pir_Type), CTy, True) else Space_C);
                  D32  : constant String := Eval_Drop32;
                  C64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), False);
                  SV   : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  DP, LP, Buf : Unbounded_String;
                  CopyL : constant String := Pir_Emit.Next_Reg (Ctx.E, "bht");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                     CB   : constant String := Emit_Byte_Len (Ctx, C64, Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", CB & ", " & CAl, "ptr", Buf, Nounwind => True);
                     Emit_Char_Fill (Ctx, To_String (Buf), Pad, C64, Is_Wide);
                     Pir_Emit.Emit_Inst (Ctx.E, CopyL & " = min_s.i64 " & C64 & ", " & SL64);
                     declare
                        CopyB : constant String := Emit_Byte_Len (Ctx, CopyL, Is_Wide);
                     begin
                        if Subp_Low = "head" then
                           Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (DP) & ", " & CopyB & ", align " & CAl);
                        else
                           declare
                              SOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "bso");
                              DOff : constant String := Pir_Emit.Next_Reg (Ctx.E, "bdo");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, SOff & " = sub.i64 " & SL64 & ", " & CopyL);
                              Pir_Emit.Emit_Inst (Ctx.E, DOff & " = sub.i64 " & C64 & ", " & CopyL);
                              declare
                                 SP2 : constant String := Emit_Char_Ptr (Ctx, To_String (DP), SOff, Is_Wide);
                                 DP2 : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), DOff, Is_Wide);
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & DP2 & ", " & SP2 & ", " & CopyB & ", align " & CAl);
                              end;
                           end;
                        end if;
                     end;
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
                        Store_BS_With_Drop (To_String (SV.Reg), BS_Max_Len (SV.Ada_Type), To_String (Buf), C64, D32);
                        return Res;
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
                     Emit_Str_Trim (Ctx, To_String (DP), SL64, S32, OutP, OutL, Is_Wide);
                     declare
                        OutB : constant String := Emit_Byte_Len (Ctx, To_String (OutL), Is_Wide);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", OutB & ", " & CAl, "ptr", Buf, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (OutP) & ", " & OutB & ", align " & CAl);
                     end;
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
                        Store_BS_With_Drop (To_String (SV.Reg), BS_Max_Len (SV.Ada_Type), To_String (Buf), To_String (OutL), "2");
                        return Res;
                     end if;
                  end;
               end;
            elsif Subp_Low = "trim" and then Node_Valid (Formal_By_Name (Formals, "left")) then
               Handled := True;
               declare
                  SE : constant Node_Id := Formal_By_Name (Formals, "source");
                  SV : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  LS : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "left"));
                  RS : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "right"));
                  DP, LP, OutP, OutL, Buf : Unbounded_String;
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Str_Trim_Set (Ctx, To_String (DP), SL64, LS, RS, OutP, OutL, Is_Wide);
                     declare
                        OutB : constant String := Emit_Byte_Len (Ctx, To_String (OutL), Is_Wide);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", OutB & ", " & CAl, "ptr", Buf, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (OutP) & ", " & OutB & ", align " & CAl);
                     end;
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
                        Store_BS_With_Drop (To_String (SV.Reg), BS_Max_Len (SV.Ada_Type), To_String (Buf), To_String (OutL), "2");
                        return Res;
                     end if;
                  end;
               end;
            elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "pattern")) then
               Handled := True;
               declare
                  SV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  PV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "pattern"));
                  GE  : constant Node_Id := Formal_By_Name (Formals, "going");
                  GV  : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
                  G32 : constant String :=
                    (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
                  DP, LP, PP, PL : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "bi1");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  Get_Str_Ptr_Len64 (Ctx, PV, PP, PL);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                     DP_M : constant String := Emit_Apply_Str_Mapping (Ctx, Formals, To_String (DP), SL64, To_String (PL), Is_Wide);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index (Ctx, DP_M, One64, SL64, To_String (PP), To_String (PL), G32, Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "index" and then Node_Valid (Formal_By_Name (Formals, "set")) then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
                  TE   : constant Node_Id := Formal_By_Name (Formals, "test");
                  GE   : constant Node_Id := Formal_By_Name (Formals, "going");
                  TV   : constant Expr_Val := (if Node_Valid (TE) then Emit_Expr (Ctx, TE) else (others => <>));
                  GV   : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
                  T32  : constant String :=
                    (if Node_Valid (TE) then Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "i32", True) else "0");
                  G32  : constant String :=
                    (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
                  DP, LP : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "bis1");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index_Set (Ctx, To_String (DP), One64, SL64, SetV, T32, G32, Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "index_non_blank" then
               Handled := True;
               declare
                  SV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  GE  : constant Node_Id := Formal_By_Name (Formals, "going");
                  GV  : constant Expr_Val := (if Node_Valid (GE) then Emit_Expr (Ctx, GE) else (others => <>));
                  G32 : constant String :=
                    (if Node_Valid (GE) then Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i32", True) else "0");
                  DP, LP : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "bnb1");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Index_Non_Blank (Ctx, To_String (DP), One64, SL64, G32, Is_Wide));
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
                     DP_M : constant String := Emit_Apply_Str_Mapping (Ctx, Formals, To_String (DP), SL64, To_String (PL), Is_Wide);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Count (Ctx, DP_M, SL64, To_String (PP), To_String (PL), Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "count" and then Node_Valid (Formal_By_Name (Formals, "set")) then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
                  DP, LP : Unbounded_String;
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Res.Kind := EK_Scalar; Res.Ada_Type := Int_T; Res.Pir_Type := To_Unbounded_String ("i32"); Res.Align := 4;
                     Res.Reg := To_Unbounded_String (Emit_Str_Count_Set (Ctx, To_String (DP), SL64, SetV, Is_Wide));
                     return Res;
                  end;
               end;
            elsif Subp_Low = "find_token" then
               Handled := True;
               declare
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "source"));
                  SetV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
                  TV   : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "test"));
                  FLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "first"));
                  LLV  : constant Expr_Val := Emit_LValue (Ctx, Formal_By_Name (Formals, "last"));
                  T32  : constant String := Emit_Int_Convert (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), "i32", True);
                  DP, LP : Unbounded_String;
                  One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "bft1");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Emit_Str_Find_Token (Ctx, To_String (DP), One64, SL64, SetV, T32, FLV, LLV, Is_Wide);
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
                  declare
                     TotB : constant String := Emit_Byte_Len (Ctx, Tot, Is_Wide);
                     RLB  : constant String := Emit_Byte_Len (Ctx, To_String (RL64), Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", TotB & ", " & CAl, "ptr", Buf, Nounwind => True);
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                     Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
                     Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & N64);
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                     Pir_Emit.Emit_Label (Ctx.E, Bd);
                     Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & RLB);
                     Pir_Emit.Emit_Inst (Ctx.E, Dst & " = ptr_add.i64 " & To_String (Buf) & ", " & Off);
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & Dst & ", " & To_String (RP) & ", " & RLB & ", align " & CAl);
                     Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                     Pir_Emit.Emit_Label (Ctx.E, Dn);
                  end;
                  Store_BS_With_Drop (Tmp, MaxL, To_String (Buf), Tot, D32);
                  Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 4;
                  Res.Reg := To_Unbounded_String (Tmp);
                  return Res;
               end;
            elsif Subp_Low = "replace_slice" or else Subp_Low = "insert"
              or else Subp_Low = "overwrite" or else Subp_Low = "delete"
            then
               Handled := True;
               declare
                  D32    : constant String := (if Subp_Low = "delete" then "2" else Eval_Drop32);
                  SV     : constant Expr_Val :=
                    (if Is_Func then Emit_Expr (Ctx, Formal_By_Name (Formals, "source"))
                     else Emit_LValue (Ctx, Formal_By_Name (Formals, "source")));
                  DP, LP : Unbounded_String;
                  SL64   : Unbounded_String;
                  Pre64  : Unbounded_String;
                  PostSt : Unbounded_String;
                  ByP    : Unbounded_String := To_Unbounded_String ("null");
                  ByL64  : Unbounded_String := To_Unbounded_String ("0");
                  PostL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bspl");
                  PostC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bspc");
                  Sum1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bss1");
                  Tot    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bstt");
                  ASz    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsas");
                  Buf    : Unbounded_String;
                  H1     : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsh1");
                  H2     : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsh2");
                  H3     : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsh3");
                  C1Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "bs1d");
                  C1Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "bs1e");
                  C2Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "bs2d");
                  C2Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "bs2e");
                  C3Do   : constant String := Pir_Emit.Next_Label (Ctx.E, "bs3d");
                  C3Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "bs3e");
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  SL64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False));
                  if Subp_Low = "replace_slice" then
                     declare
                        LoV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "low"));
                        HiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "high"));
                        ByV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "by"));
                        Lo64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LoV.Reg), To_String (LoV.Pir_Type), False);
                        Hi64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (HiV.Reg), To_String (HiV.Pir_Type), False);
                        LP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslp");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb2");
                        B4   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb4");
                        NonE : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsne");
                        B3   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb3");
                        BadH : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsbh");
                        Bad1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsbd1");
                        Bad2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsbd2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bspr");
                        PSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsps");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, ByV, ByP, ByL64);
                        -- RM A.4.4(58): Index_Error if Low > Length(Source) + 1 or High < 0
                        -- (or Low < 1, or Low <= High and High > Length(Source))
                        Pir_Emit.Emit_Inst (Ctx.E, LP1  & " = add.i64 " & To_String (SL64) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B1   & " = cmp_lt_s.i64 " & Lo64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2   & " = cmp_gt_s.i64 " & Lo64 & ", " & LP1);
                        Pir_Emit.Emit_Inst (Ctx.E, B4   & " = cmp_lt_s.i64 " & Hi64 & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, NonE & " = cmp_le_s.i64 " & Lo64 & ", " & Hi64);
                        Pir_Emit.Emit_Inst (Ctx.E, B3   & " = cmp_gt_s.i64 " & Hi64 & ", " & To_String (SL64));
                        Pir_Emit.Emit_Inst (Ctx.E, BadH & " = and.i8 " & NonE & ", " & B3);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad1 & " = or.i8 " & B1 & ", " & B2);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad2 & " = or.i8 " & Bad1 & ", " & B4);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Bad2 & ", " & BadH);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = sub.i64 " & Lo64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, PSt & " = max_s.i64 " & Pre & ", " & Hi64);
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (PSt);
                     end;
                  elsif Subp_Low = "insert" then
                     declare
                        BfV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "before"));
                        NiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "new_item"));
                        Bf64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (BfV.Reg), To_String (BfV.Pir_Type), False);
                        LP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslp");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bspr");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NiV, ByP, ByL64);
                        Pir_Emit.Emit_Inst (Ctx.E, LP1 & " = add.i64 " & To_String (SL64) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Bf64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Bf64 & ", " & LP1);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = sub.i64 " & Bf64 & ", 1");
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (Pre);
                     end;
                  elsif Subp_Low = "overwrite" then
                     declare
                        PoV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "position"));
                        NiV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "new_item"));
                        Po64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (PoV.Reg), To_String (PoV.Pir_Type), False);
                        LP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bslp");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb2");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsbd");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bspr");
                        EndP : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsep");
                     begin
                        Get_Str_Ptr_Len64 (Ctx, NiV, ByP, ByL64);
                        Pir_Emit.Emit_Inst (Ctx.E, LP1 & " = add.i64 " & To_String (SL64) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Po64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Po64 & ", " & LP1);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre  & " = sub.i64 " & Po64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, EndP & " = add.i64 " & Pre & ", " & To_String (ByL64));
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (EndP);
                     end;
                  else
                     -- delete (Source, From, Through)
                     declare
                        FrV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "from"));
                        ThV  : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "through"));
                        Fr64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (FrV.Reg), To_String (FrV.Pir_Type), False);
                        Th64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (ThV.Reg), To_String (ThV.Pir_Type), False);
                        Leq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsle");
                        B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb1");
                        B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb2");
                        B12  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsb12");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsbd");
                        FM1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsfm");
                        Pre  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bspr");
                        PSt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bsps");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Leq & " = cmp_le_s.i64 " & Fr64 & ", " & Th64);
                        Pir_Emit.Emit_Inst (Ctx.E, B1  & " = cmp_lt_s.i64 " & Fr64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, B2  & " = cmp_gt_s.i64 " & Th64 & ", " & To_String (SL64));
                        Pir_Emit.Emit_Inst (Ctx.E, B12 & " = or.i8 " & B1 & ", " & B2);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = and.i8 " & Leq & ", " & B12);
                        Emit_Check_Fail_If (Ctx, Bad, "@__ada_exc_index_error");
                        Pir_Emit.Emit_Inst (Ctx.E, FM1 & " = sub.i64 " & Fr64 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Pre & " = select.i64 " & Leq & ", " & FM1 & ", " & To_String (SL64));
                        Pir_Emit.Emit_Inst (Ctx.E, PSt & " = select.i64 " & Leq & ", " & Th64 & ", " & To_String (SL64));
                        Pre64  := To_Unbounded_String (Pre);
                        PostSt := To_Unbounded_String (PSt);
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, PostL & " = sub.i64 " & To_String (SL64) & ", " & To_String (PostSt));
                  Pir_Emit.Emit_Inst (Ctx.E, PostC & " = max_s.i64 " & PostL & ", 0");
                  Pir_Emit.Emit_Inst (Ctx.E, Sum1  & " = add.i64 " & To_String (Pre64) & ", " & To_String (ByL64));
                  Pir_Emit.Emit_Inst (Ctx.E, Tot   & " = add.i64 " & Sum1 & ", " & PostC);
                  Pir_Emit.Emit_Inst (Ctx.E, ASz   & " = max_s.i64 " & Tot & ", 1");
                  declare
                     AB : constant String := Emit_Byte_Len (Ctx, ASz, Is_Wide);
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AB & ", " & CAl, "ptr", Buf, Nounwind => True);
                  end;
                  Pir_Emit.Emit_Inst (Ctx.E, H1 & " = cmp_gt_s.i64 " & To_String (Pre64) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H1 & ", " & C1Do & ", " & C1Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C1Do);
                  declare
                     B1 : constant String := Emit_Byte_Len (Ctx, To_String (Pre64), Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & To_String (Buf) & ", " & To_String (DP) & ", " & B1 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C1Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C1Dn);
                  Pir_Emit.Emit_Inst (Ctx.E, H2 & " = cmp_gt_s.i64 " & To_String (ByL64) & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H2 & ", " & C2Do & ", " & C2Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C2Do);
                  declare
                     B2 : constant String := Emit_Byte_Len (Ctx, To_String (ByL64), Is_Wide);
                     P2_W : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), To_String (Pre64), Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & P2_W & ", " & To_String (ByP) & ", " & B2 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C2Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C2Dn);
                  Pir_Emit.Emit_Inst (Ctx.E, H3 & " = cmp_gt_s.i64 " & PostC & ", 0");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & H3 & ", " & C3Do & ", " & C3Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C3Do);
                  declare
                     P3_W   : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), Sum1, Is_Wide);
                     Src3_W : constant String := Emit_Char_Ptr (Ctx, To_String (DP), To_String (PostSt), Is_Wide);
                     B3     : constant String := Emit_Byte_Len (Ctx, PostC, Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "memcpy " & P3_W & ", " & Src3_W & ", " & B3 & ", align " & CAl);
                  end;
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & C3Dn);
                  Pir_Emit.Emit_Label (Ctx.E, C3Dn);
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
                     Store_BS_With_Drop (To_String (SV.Reg), BS_Max_Len (SV.Ada_Type), To_String (Buf), Tot, D32);
                     return Res;
                  end if;
               end;
            elsif Subp_Low = "translate" then
               Handled := True;
               declare
                  SE     : constant Node_Id := Formal_By_Name (Formals, "source");
                  SV     : constant Expr_Val := (if Is_Func then Emit_Expr (Ctx, SE) else Emit_LValue (Ctx, SE));
                  MV     : constant Expr_Val := Emit_Char_Map_Expr (Ctx, Formal_By_Name (Formals, "mapping"), Is_Wide);
                  DP, LP : Unbounded_String;
                  ASz    : constant String := Pir_Emit.Next_Reg (Ctx.E, "bta");
                  Buf    : Unbounded_String;
               begin
                  Load_BS (To_String (SV.Reg), DP, LP);
                  declare
                     SL64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LP), "i32", False);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, ASz & " = max_s.i64 " & SL64 & ", 1");
                     declare
                        AB : constant String := Emit_Byte_Len (Ctx, ASz, Is_Wide);
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", AB & ", " & CAl, "ptr", Buf, Nounwind => True);
                     end;
                     Emit_Str_Translate_Buf (Ctx, To_String (DP), SL64, MV, To_String (Buf), Is_Wide);
                     if Is_Func then
                        declare
                           MaxL : Natural;
                           Tmp  : constant String := Alloc_BS_Ret (MaxL);
                        begin
                           Store_BS_With_Drop (Tmp, MaxL, To_String (Buf), SL64, "2");
                           Res.Kind := EK_Addr; Res.Ada_Type := Ret_T; Res.Pir_Type := To_Unbounded_String ("ptr"); Res.Align := 4;
                           Res.Reg := To_Unbounded_String (Tmp);
                           return Res;
                        end;
                     else
                        Store_BS_With_Drop (To_String (SV.Reg), BS_Max_Len (SV.Ada_Type), To_String (Buf), SL64, "2");
                        return Res;
                     end if;
                  end;
               end;
            end if;
         end;
      end if;

      -- =====================================================================
      -- 15c. Ada.Strings.Maps & Ada.Strings.Wide_Maps
      --      (Maps: [256 x i8]; Wide_Maps: { Data: i64 } handle where
      --       Data=0 is Null_Set/Identity, 1..12/1..3 are Wide_Constants,
      --       else heap ptr to [65536 x i8] / [65536 x i16])
      -- =====================================================================
      if Pkg_Path = "ada.strings.maps" or else Pkg_Path = "ada.strings.wide_maps" then
         declare
            Is_Wide : constant Boolean := (Pkg_Path = "ada.strings.wide_maps");
            Card    : constant Natural := (if Is_Wide then 65536 else 256);
            Card_S  : constant String  := Pir_Emit.Img (Card);
            CTy     : constant String  := (if Is_Wide then "i16" else "i8");
            CAl     : constant String  := (if Is_Wide then "2" else "1");
            C_Aln   : constant Natural := (if Is_Wide then 2 else 1);
            ESz     : constant Natural := (if Is_Wide then 2 else 1);
            C_Decl  : constant Node_Id :=
              (if Ctx.Sem /= null then
                 (if Is_Wide then Ctx.Sem.Std.Wide_Char_Decl else Char_T)
               else Char_T);

            function Alloc_Char_Set return String is
               R : Unbounded_String;
            begin
               if Is_Wide then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", "65536", "ptr", R, Nounwind => True);
                  return To_String (R);
               else
                  declare
                     S : constant String := Pir_Emit.Next_Reg (Ctx.E, "cs");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, S & " = alloca [256 x i8], align 1");
                     return S;
                  end;
               end if;
            end Alloc_Char_Set;

            function Alloc_Char_Map return String is
               R : Unbounded_String;
            begin
               if Is_Wide then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", "131072", "ptr", R, Nounwind => True);
                  return To_String (R);
               else
                  declare
                     S : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmo");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, S & " = alloca [256 x i8], align 1");
                     return S;
                  end;
               end if;
            end Alloc_Char_Map;

            function Wrap_Handle_Res (Buf : String) return Expr_Val is
               OutV : Expr_Val;
            begin
               if Is_Wide then
                  declare
                     D64  : constant String := Pir_Emit.Next_Reg (Ctx.E, "whd");
                     Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "whs");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, Slot & " = alloca i64, align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, D64 & " = ptrtoint.i64 " & Buf);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & D64 & ", " & Slot & ", align 8");
                     OutV.Kind := EK_Addr; OutV.Ada_Type := Ret_T; OutV.Pir_Type := To_Unbounded_String ("ptr");
                     OutV.Align := 8; OutV.Reg := To_Unbounded_String (Slot);
                     return OutV;
                  end;
               else
                  OutV.Kind := EK_Addr; OutV.Ada_Type := Ret_T; OutV.Pir_Type := To_Unbounded_String ("ptr");
                  OutV.Align := 1; OutV.Reg := To_Unbounded_String (Buf);
                  return OutV;
               end if;
            end Wrap_Handle_Res;

            function Load_Set_Bit (Set_Base, Idx64 : String) return String is
            begin
               if Is_Wide then
                  declare
                     Fn   : constant String := Ensure_Wide_Set_In_Helper (Ctx);
                     Ch16 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsc");
                     R    : Unbounded_String;
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Ch16 & " = trunc.i16 " & Idx64);
                     Emit_Call_Or_Invoke (Ctx, Fn, Set_Base & ", " & Ch16, "i8", R, Nounwind => True);
                     return To_String (R);
                  end;
               else
                  declare
                     EP : constant String := Pir_Emit.Next_Reg (Ctx.E, "mse");
                     B  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msb");
                     R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msr");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & Set_Base & ", " & Idx64);
                     Pir_Emit.Emit_Inst (Ctx.E, B  & " = load.i8 " & EP & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, R  & " = cmp_ne.i8 " & B & ", 0");
                     return R;
                  end;
               end if;
            end Load_Set_Bit;

            function Prep_Set_Base (SV : Expr_Val) return String is
            begin
               if Is_Wide then
                  declare
                     D : constant String := Pir_Emit.Next_Reg (Ctx.E, "wsd");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, D & " = load.i64 " & To_String (SV.Reg) & ", align 8");
                     return D;
                  end;
               else
                  return To_String (SV.Reg);
               end if;
            end Prep_Set_Base;
         begin
         if Subp_Low = "to_set" then
            Handled := True;
            declare
               AV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               ATI  : constant Type_Info := Get_Type_Info (Ctx, AV.Ada_Type);
               OutS : constant String := Alloc_Char_Set;
            begin
               Pir_Emit.Emit_Inst (Ctx.E, "memset " & OutS & ", 0, " & Card_S & ", align 1");
               if AV.Kind = EK_Scalar then
                  declare
                     C64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (AV.Reg), To_String (AV.Pir_Type), True);
                     EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cse");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & OutS & ", " & C64);
                     Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & EP & ", align 1");
                  end;
               elsif ATI.Kind = TK_Record then
                  declare
                     P1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csp1");
                     LoC : constant String := Pir_Emit.Next_Reg (Ctx.E, "cslo");
                     HiC : constant String := Pir_Emit.Next_Reg (Ctx.E, "cshi");
                     Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_lp");
                     Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_bd");
                     Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "cs_dn");
                     I_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "csi");
                     Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "csc");
                     EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csep");
                     Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "csn");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, LoC & " = load." & CTy & " " & To_String (AV.Reg) & ", align " & CAl);
                     Pir_Emit.Emit_Inst (Ctx.E, P1  & " = ptr_add.i64 " & To_String (AV.Reg) & ", " & Pir_Emit.Img (ESz));
                     Pir_Emit.Emit_Inst (Ctx.E, HiC & " = load." & CTy & " " & P1 & ", align " & CAl);
                     declare
                        Lo6 : constant String := Emit_Widen_To_I64 (Ctx, LoC, CTy, True);
                        Hi6 : constant String := Emit_Widen_To_I64 (Ctx, HiC, CTy, True);
                     begin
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
                  end;
               else
                  declare
                     Comp_T  : constant Node_Id := Array_Component_Type (AV.Ada_Type);
                     Comp_TI : constant Type_Info := Get_Type_Info (Ctx, Comp_T);
                     SP, SL  : Unbounded_String;
                  begin
                     Get_Str_Ptr_Len64 (Ctx, AV, SP, SL);
                     if Comp_TI.Kind = TK_Record then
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
                           LoC : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrlo");
                           HiC : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrhi");
                           Lo6 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrl6");
                           Hi6 : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrh6");
                           II  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrij");
                           IC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csric");
                           EP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrep");
                           INx : constant String := Pir_Emit.Next_Reg (Ctx.E, "csrin");
                           OIN : constant String := Pir_Emit.Next_Reg (Ctx.E, "csron");
                           RSz : constant Natural := Natural'Max (2 * ESz, Elem_Storage_Size (Comp_TI));
                        begin
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & OLp & "(0)");
                           Pir_Emit.Emit_Label (Ctx.E, OLp, OI & ": i64");
                           Pir_Emit.Emit_Inst (Ctx.E, OC & " = cmp_lt_s.i64 " & OI & ", " & To_String (SL));
                           Pir_Emit.Emit_Term (Ctx.E, "br " & OC & ", " & OBd & ", " & Dn);
                           Pir_Emit.Emit_Label (Ctx.E, OBd);
                           Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & OI & ", " & Pir_Emit.Img (RSz));
                           Pir_Emit.Emit_Inst (Ctx.E, RP  & " = ptr_add.i64 " & To_String (SP) & ", " & Off);
                           Pir_Emit.Emit_Inst (Ctx.E, LoC & " = load." & CTy & " " & RP & ", align " & CAl);
                           Pir_Emit.Emit_Inst (Ctx.E, RP1 & " = ptr_add.i64 " & RP & ", " & Pir_Emit.Img (ESz));
                           Pir_Emit.Emit_Inst (Ctx.E, HiC & " = load." & CTy & " " & RP1 & ", align " & CAl);
                           Pir_Emit.Emit_Inst (Ctx.E, Lo6 & " = zext.i64 " & LoC);
                           Pir_Emit.Emit_Inst (Ctx.E, Hi6 & " = zext.i64 " & HiC);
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
                        declare
                           Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "css_lp");
                           Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "css_bd");
                           Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "css_dn");
                           Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "cssi");
                           Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "cssc");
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
                           declare
                              CP : constant String := Emit_Char_Ptr (Ctx, To_String (SP), Idx, Is_Wide);
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Ch & " = load." & CTy & " " & CP & ", align " & CAl);
                           end;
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
               return Wrap_Handle_Res (OutS);
            end;
         elsif Subp_Low = "is_in" then
            Handled := True;
            declare
               EV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "element"));
               SV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "set"));
               EC : constant String := Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), CTy, True);
            begin
               Res.Kind := EK_Scalar; Res.Ada_Type := Bool_T; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
               Res.Reg := To_Unbounded_String (Emit_Set_Contains (Ctx, SV, EC, Is_Wide));
               return Res;
            end;
         elsif Subp_Low = "is_subset" or else Subp_Low = """<=""" or else Subp_Low = """=""" then
            Handled := True;
            declare
               LV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               RV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (2)));
               LB  : constant String := Prep_Set_Base (LV);
               RB  : constant String := Prep_Set_Base (RV);
               Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_lp");
               Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_bd");
               Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_dn");
               Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "msi");
               Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "msc");
               Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mso");
               Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "msn");
               ResR : constant String := Pir_Emit.Next_Reg (Ctx.E, "msr");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Card_S);
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(1)");
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               declare
                  B1 : constant String := Load_Set_Bit (LB, Idx);
                  B2 : constant String := Load_Set_Bit (RB, Idx);
               begin
                  if Subp_Low = """=""" then
                     Pir_Emit.Emit_Inst (Ctx.E, Ok & " = cmp_eq.i8 " & B1 & ", " & B2);
                  else
                     declare
                        NL : constant String := Pir_Emit.Next_Reg (Ctx.E, "msnl");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, NL & " = xor.i8 " & B1 & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Ok & " = or.i8 " & NL & ", " & B2);
                     end;
                  end if;
               end;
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
               LB   : constant String := Prep_Set_Base (LV);
               RB   : constant String := (if Subp_Low = """not""" then LB else Prep_Set_Base (RV));
               OutS : constant String := Alloc_Char_Set;
               Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "mb_lp");
               Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "mb_bd");
               Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "mb_dn");
               Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbi");
               Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbc");
               OutB : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbo");
               DP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbd");
               Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mbn");
            begin
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Card_S);
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               declare
                  B1 : constant String := Load_Set_Bit (LB, Idx);
               begin
                  if Subp_Low = """not""" then
                     Pir_Emit.Emit_Inst (Ctx.E, OutB & " = xor.i8 " & B1 & ", 1");
                  else
                     declare
                        B2 : constant String := Load_Set_Bit (RB, Idx);
                     begin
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
                     end;
                  end if;
               end;
               Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & OutS & ", " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & OutB & ", " & DP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn);
               return Wrap_Handle_Res (OutS);
            end;
         elsif Subp_Low = "to_mapping" then
            Handled := True;
            declare
               FV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "from"));
               TV    : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "to"));
               FP, FL, TP, TL : Unbounded_String;
               DiffL : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmd");
               OutM  : constant String := Alloc_Char_Map;
               SeenU : Unbounded_String;
               ILp   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_il");
               IBd   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_ib");
               IDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_id");
               II    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmi");
               IC    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmc");
               IB    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmb");
               INx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmn");
               FLp   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_fl");
               FBd   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_fb");
               FDn   : constant String := Pir_Emit.Next_Label (Ctx.E, "tm_fd");
               FI    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfi");
               FCnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfc");
               FCh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfb");
               TCh   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmtb");
               F64   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmf6");
               SP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmsp");
               SV    : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmsv");
               Dup   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmdu");
               FNx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmfn");
            begin
               if Is_Wide then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", "65536, 1", "ptr", SeenU, Nounwind => True);
               else
                  declare
                     S : constant String := Pir_Emit.Next_Reg (Ctx.E, "tmsn");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, S & " = alloca [256 x i8], align 1");
                     SeenU := To_Unbounded_String (S);
                  end;
               end if;
               Get_Str_Ptr_Len64 (Ctx, FV, FP, FL);
               Get_Str_Ptr_Len64 (Ctx, TV, TP, TL);
               Pir_Emit.Emit_Inst (Ctx.E, DiffL & " = cmp_ne.i64 " & To_String (FL) & ", " & To_String (TL));
               Emit_Check_Fail_If (Ctx, DiffL, "@__ada_exc_translation_error");
               Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (SeenU) & ", 0, " & Card_S & ", align 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & ILp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, ILp, II & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, IC & " = cmp_lt_s.i64 " & II & ", " & Card_S);
               Pir_Emit.Emit_Term (Ctx.E, "br " & IC & ", " & IBd & ", " & IDn);
               Pir_Emit.Emit_Label (Ctx.E, IBd);
               Pir_Emit.Emit_Inst (Ctx.E, IB & " = trunc." & CTy & " " & II);
               declare
                  IP : constant String := Emit_Char_Ptr (Ctx, OutM, II, Is_Wide);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & IB & ", " & IP & ", align " & CAl);
               end;
               Pir_Emit.Emit_Inst (Ctx.E, INx & " = add.i64 " & II & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & ILp & "(" & INx & ")");
               Pir_Emit.Emit_Label (Ctx.E, IDn);
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & FLp & "(0)");
               Pir_Emit.Emit_Label (Ctx.E, FLp, FI & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, FCnd & " = cmp_lt_s.i64 " & FI & ", " & To_String (FL));
               Pir_Emit.Emit_Term (Ctx.E, "br " & FCnd & ", " & FBd & ", " & FDn);
               Pir_Emit.Emit_Label (Ctx.E, FBd);
               declare
                  FCP : constant String := Emit_Char_Ptr (Ctx, To_String (FP), FI, Is_Wide);
                  TCP : constant String := Emit_Char_Ptr (Ctx, To_String (TP), FI, Is_Wide);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, FCh & " = load." & CTy & " " & FCP & ", align " & CAl);
                  Pir_Emit.Emit_Inst (Ctx.E, TCh & " = load." & CTy & " " & TCP & ", align " & CAl);
               end;
               Pir_Emit.Emit_Inst (Ctx.E, F64 & " = zext.i64 " & FCh);
               Pir_Emit.Emit_Inst (Ctx.E, SP  & " = ptr_add.i64 " & To_String (SeenU) & ", " & F64);
               Pir_Emit.Emit_Inst (Ctx.E, SV  & " = load.i8 " & SP & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, Dup & " = cmp_ne.i8 " & SV & ", 0");
               Emit_Check_Fail_If (Ctx, Dup, "@__ada_exc_translation_error");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & SP & ", align 1");
               declare
                  MP : constant String := Emit_Char_Ptr (Ctx, OutM, F64, Is_Wide);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & TCh & ", " & MP & ", align " & CAl);
               end;
               Pir_Emit.Emit_Inst (Ctx.E, FNx & " = add.i64 " & FI & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & FLp & "(" & FNx & ")");
               Pir_Emit.Emit_Label (Ctx.E, FDn);
               return Wrap_Handle_Res (OutM);
            end;
         elsif Subp_Low = "value" then
            Handled := True;
            declare
               MV : constant Expr_Val := Emit_Char_Map_Expr (Ctx, Formal_By_Name (Formals, "map"), Is_Wide);
               EV : constant Expr_Val := Emit_Expr (Ctx, Formal_By_Name (Formals, "element"));
               EC : constant String := Emit_Int_Convert (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), CTy, True);
            begin
               if Is_Wide then
                  declare
                     Fn   : constant String := Ensure_Wide_Map_Val_Helper (Ctx);
                     Data : constant String := Pir_Emit.Next_Reg (Ctx.E, "wmd");
                     OutR : Unbounded_String;
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Data & " = load.i64 " & To_String (MV.Reg) & ", align 8");
                     Emit_Call_Or_Invoke (Ctx, Fn, Data & ", " & EC, "i16", OutR, Nounwind => True);
                     Res.Kind := EK_Scalar; Res.Ada_Type := C_Decl; Res.Pir_Type := To_Unbounded_String ("i16"); Res.Align := 2;
                     Res.Reg := OutR;
                     return Res;
                  end;
               else
                  declare
                     Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_lp");
                     Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_bd");
                     Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "mv_dn");
                     Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvi");
                     Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvc");
                     MB   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvb");
                     NZ   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvnz");
                     Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvn");
                     IsId : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvid");
                     C64  : constant String := Emit_Widen_To_I64 (Ctx, EC, "i8", True);
                     MP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvmp");
                     EP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvep");
                     Val  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvv");
                     Sel  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mvs");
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
                     Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select.i8 " & IsId & ", " & EC & ", " & Val);
                     Res.Kind := EK_Scalar; Res.Ada_Type := C_Decl; Res.Pir_Type := To_Unbounded_String ("i8"); Res.Align := 1;
                     Res.Reg := To_Unbounded_String (Sel);
                     return Res;
                  end;
               end if;
            end;
         elsif Subp_Low = "to_sequence" then
            Handled := True;
            declare
               SV  : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               SB  : constant String := Prep_Set_Base (SV);
               Buf : Unbounded_String;
               Lp  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_lp");
               Bd  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_bd");
               Add : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_ad");
               Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "ms_dn");
               Idx : constant String := Pir_Emit.Next_Reg (Ctx.E, "msi");
               Cnt : constant String := Pir_Emit.Next_Reg (Ctx.E, "msc");
               Cnd : constant String := Pir_Emit.Next_Reg (Ctx.E, "msk");
               Ch  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msch");
               NC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msnc");
               Nx1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "msx1");
               Nx2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "msx2");
               FC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "msfc");
               L32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "msl32");
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Pir_Emit.Img (Card * ESz) & ", " & CAl, "ptr", Buf, Nounwind => True);
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0, 0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64, " & Cnt & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Card_S);
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(" & Cnt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               declare
                  NZ : constant String := Load_Set_Bit (SB, Idx);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Nx1 & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Add & ", " & Lp & "(" & Nx1 & ", " & Cnt & ")");
               end;
               Pir_Emit.Emit_Label (Ctx.E, Add);
               declare
                  DP : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), Cnt, Is_Wide);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Ch & " = trunc." & CTy & " " & Idx);
                  Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & Ch & ", " & DP & ", align " & CAl);
               end;
               Pir_Emit.Emit_Inst (Ctx.E, NC  & " = add.i64 " & Cnt & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, Nx2 & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nx2 & ", " & NC & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn, FC & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, L32 & " = trunc.i32 " & FC);
               return Make_Str_Slice (Ctx, To_String (Buf), L32, Is_Wide);
            end;
         elsif Subp_Low = "to_domain" or else Subp_Low = "to_range" then
            Handled := True;
            declare
               MV    : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               IsDom : constant Boolean := (Subp_Low = "to_domain");
               Buf   : Unbounded_String;
               Lp    : constant String := Pir_Emit.Next_Label (Ctx.E, "md_lp");
               Bd    : constant String := Pir_Emit.Next_Label (Ctx.E, "md_bd");
               Add   : constant String := Pir_Emit.Next_Label (Ctx.E, "md_ad");
               Dn    : constant String := Pir_Emit.Next_Label (Ctx.E, "md_dn");
               Idx   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdi");
               Cnt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdc");
               Cnd   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdk");
               Ch    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdch");
               Dif   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mddf");
               NC    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdnc");
               Nx1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdx1");
               Nx2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdx2");
               FC    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdfc");
               L32   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdl32");
               WData : Unbounded_String;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Pir_Emit.Img (Card * ESz) & ", " & CAl, "ptr", Buf, Nounwind => True);
               if Is_Wide then
                  declare
                     D   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdd");
                     Is0 : constant String := Pir_Emit.Next_Reg (Ctx.E, "md0");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, D   & " = load.i64 " & To_String (MV.Reg) & ", align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, Is0 & " = cmp_eq.i64 " & D & ", 0");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & Is0 & ", " & Dn & "(0), " & Lp & "(0, 0)");
                     WData := To_Unbounded_String (D);
                  end;
               else
                  declare
                     ZL   : constant String := Pir_Emit.Next_Label (Ctx.E, "mdz_l");
                     ZB   : constant String := Pir_Emit.Next_Label (Ctx.E, "mdz_b");
                     ZD   : constant String := Pir_Emit.Next_Label (Ctx.E, "mdz_d");
                     ZI   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdzi");
                     ZC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdzc");
                     ZP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdzp");
                     ZV   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdzv");
                     ZN   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdzn");
                     ZX   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdzx");
                     IsId : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdid");
                  begin
                     Pir_Emit.Emit_Term (Ctx.E, "jmp " & ZL & "(0)");
                     Pir_Emit.Emit_Label (Ctx.E, ZL, ZI & ": i64");
                     Pir_Emit.Emit_Inst (Ctx.E, ZC & " = cmp_lt_s.i64 " & ZI & ", 256");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & ZC & ", " & ZB & ", " & ZD & "(1)");
                     Pir_Emit.Emit_Label (Ctx.E, ZB);
                     Pir_Emit.Emit_Inst (Ctx.E, ZP & " = ptr_add.i64 " & To_String (MV.Reg) & ", " & ZI);
                     Pir_Emit.Emit_Inst (Ctx.E, ZV & " = load.i8 " & ZP & ", align 1");
                     Pir_Emit.Emit_Inst (Ctx.E, ZN & " = cmp_ne.i8 " & ZV & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, ZX & " = add.i64 " & ZI & ", 1");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & ZN & ", " & ZD & "(0), " & ZL & "(" & ZX & ")");
                     Pir_Emit.Emit_Label (Ctx.E, ZD, IsId & ": i8");
                     Pir_Emit.Emit_Term (Ctx.E, "br " & IsId & ", " & Dn & "(0), " & Lp & "(0, 0)");
                  end;
               end if;
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64, " & Cnt & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Card_S);
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(" & Cnt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               Pir_Emit.Emit_Inst (Ctx.E, Ch & " = trunc." & CTy & " " & Idx);
               declare
                  V_Reg : Unbounded_String;
               begin
                  if Is_Wide then
                     Emit_Call_Or_Invoke (Ctx, Ensure_Wide_Map_Val_Helper (Ctx), To_String (WData) & ", " & Ch, "i16", V_Reg, Nounwind => True);
                  else
                     declare
                        EP : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdep");
                        V  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdv");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & To_String (MV.Reg) & ", " & Idx);
                        Pir_Emit.Emit_Inst (Ctx.E, V  & " = load.i8 " & EP & ", align 1");
                        V_Reg := To_Unbounded_String (V);
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, Dif & " = cmp_ne." & CTy & " " & To_String (V_Reg) & ", " & Ch);
                  Pir_Emit.Emit_Inst (Ctx.E, Nx1 & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Dif & ", " & Add & ", " & Lp & "(" & Nx1 & ", " & Cnt & ")");
                  Pir_Emit.Emit_Label (Ctx.E, Add);
                  declare
                     DP : constant String := Emit_Char_Ptr (Ctx, To_String (Buf), Cnt, Is_Wide);
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & (if IsDom then Ch else To_String (V_Reg)) & ", " & DP & ", align " & CAl);
                  end;
               end;
               Pir_Emit.Emit_Inst (Ctx.E, NC  & " = add.i64 " & Cnt & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, Nx2 & " = add.i64 " & Idx & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nx2 & ", " & NC & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn, FC & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, L32 & " = trunc.i32 " & FC);
               return Make_Str_Slice (Ctx, To_String (Buf), L32, Is_Wide);
            end;
         elsif Subp_Low = "to_ranges" then
            Handled := True;
            declare
               SV   : constant Expr_Val := Emit_Expr (Ctx, Effective_Actual (Formals.Element (1)));
               SB   : constant String := Prep_Set_Base (SV);
               Buf  : Unbounded_String;
               Lp   : constant String := Pir_Emit.Next_Label (Ctx.E, "mr_lp");
               Bd   : constant String := Pir_Emit.Next_Label (Ctx.E, "mr_bd");
               Run  : constant String := Pir_Emit.Next_Label (Ctx.E, "mr_rn");
               RunB : constant String := Pir_Emit.Next_Label (Ctx.E, "mr_rb");
               Emit : constant String := Pir_Emit.Next_Label (Ctx.E, "mr_em");
               Dn   : constant String := Pir_Emit.Next_Label (Ctx.E, "mr_dn");
               Idx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mri");
               Cnt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrc");
               Cnd  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrk");
               Nx0  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrx0");
               RI   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrri");
               RC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrrc");
               RNx  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrrx");
               EndI : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrei");
               Hi64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrhi");
               LoC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrlo");
               HiC  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrhi8");
               Off  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrof");
               DP1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrd1");
               DP2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrd2");
               NC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrnc");
               FC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrfc");
               One64 : constant String := Emit_Int_Const (Ctx, 1, "i64", "mr1");
               RSz  : constant Natural := 2 * ESz;
               BufB : constant Natural := (Card / 2 + 1) * RSz;
            begin
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Pir_Emit.Img (BufB) & ", " & CAl, "ptr", Buf, Nounwind => True);
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(0, 0)");
               Pir_Emit.Emit_Label (Ctx.E, Lp, Idx & ": i64, " & Cnt & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Card_S);
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn & "(" & Cnt & ")");
               Pir_Emit.Emit_Label (Ctx.E, Bd);
               declare
                  NZ : constant String := Load_Set_Bit (SB, Idx);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Nx0 & " = add.i64 " & Idx & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & NZ & ", " & Run & "(" & Nx0 & "), " & Lp & "(" & Nx0 & ", " & Cnt & ")");
               end;
               Pir_Emit.Emit_Label (Ctx.E, Run, RI & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, RC  & " = cmp_lt_s.i64 " & RI & ", " & Card_S);
               Pir_Emit.Emit_Term (Ctx.E, "br " & RC & ", " & RunB & ", " & Emit & "(" & RI & ")");
               Pir_Emit.Emit_Label (Ctx.E, RunB);
               declare
                  RNZ : constant String := Load_Set_Bit (SB, RI);
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, RNx & " = add.i64 " & RI & ", 1");
                  Pir_Emit.Emit_Term (Ctx.E, "br " & RNZ & ", " & Run & "(" & RNx & "), " & Emit & "(" & RI & ")");
               end;
               Pir_Emit.Emit_Label (Ctx.E, Emit, EndI & ": i64");
               Pir_Emit.Emit_Inst (Ctx.E, Hi64 & " = sub.i64 " & EndI & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, LoC  & " = trunc." & CTy & " " & Idx);
               Pir_Emit.Emit_Inst (Ctx.E, HiC  & " = trunc." & CTy & " " & Hi64);
               Pir_Emit.Emit_Inst (Ctx.E, Off  & " = mul.i64 " & Cnt & ", " & Pir_Emit.Img (RSz));
               Pir_Emit.Emit_Inst (Ctx.E, DP1  & " = ptr_add.i64 " & To_String (Buf) & ", " & Off);
               Pir_Emit.Emit_Inst (Ctx.E, DP2  & " = ptr_add.i64 " & DP1 & ", " & Pir_Emit.Img (ESz));
               Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & LoC & ", " & DP1 & ", align " & CAl);
               Pir_Emit.Emit_Inst (Ctx.E, "store." & CTy & " " & HiC & ", " & DP2 & ", align " & CAl);
               Pir_Emit.Emit_Inst (Ctx.E, NC   & " = add.i64 " & Cnt & ", 1");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Lp & "(" & EndI & ", " & NC & ")");
               Pir_Emit.Emit_Label (Ctx.E, Dn, FC & ": i64");
               Res.Kind := EK_Slice;
               Res.Reg := Buf;
               Res.Ada_Type := Ret_T;
               Res.Pir_Type := To_Unbounded_String ("ptr");
               Res.Align := C_Aln;
               Res.NDims := 1;
               Res.First_Regs (1) := To_Unbounded_String (One64);
               Res.Last_Regs (1)  := To_Unbounded_String (FC);
               return Res;
            end;
         end if;
         end;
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

   -- Synchronize inherited and corresponding discriminants across untagged derived
   -- record view conversions (RM 3.7(18), 4.6(51)):
   --   e.g. `type Child (D2 : Index) is new Parent (D1 => D2);`
   --   - Copy-in  (Parent -> Child): copies Parent.D1 -> Child.D1 and Parent.D1 -> Child.D2,
   --     and checks any fixed discriminant constraint on the derived type.
   --   - Copy-out (Child -> Parent): propagates Child.D2 -> Child.D1 (when Only_Flatten_Src)
   --     and Child.D2 -> Parent.D1.
   procedure Emit_Sync_Derived_Record_Discs
     (Ctx              : in out Context;
      Dst_Ptr          : String;
      Dst_Type         : Node_Id;
      Src_Ptr          : String;
      Src_Type         : Node_Id;
      Only_Flatten_Src : Boolean := False)
   is
      Src_Full : constant Node_Id :=
        (if Node_Valid (Src_Type) then Full_Type_Decl (Base_Type_Decl (Src_Type)) else Nil_Node_Id);
      Dst_Full : constant Node_Id :=
        (if Node_Valid (Dst_Type) then Full_Type_Decl (Base_Type_Decl (Dst_Type)) else Nil_Node_Id);

      function Next_Derived_Parent (T : Node_Id) return Node_Id is
         TR  : constant Node_Rec := Get_Node (T);
         Par : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (TR.C2)
           and then Get_Node (TR.C2).Elem_Kind = A_Definition
           and then Get_Node (TR.C2).Def_Kind = A_Type_Definition
           and then Get_Node (TR.C2).Type_Kind = A_Derived_Type_Definition
           and then Node_Valid (Get_Node (TR.C2).C1)
         then
            declare
               Sub : Node_Id := Get_Node (TR.C2).C1;
            begin
               if Get_Node (Sub).Elem_Kind = A_Definition
                 and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Sub).C1)
               then
                  Sub := Get_Node (Sub).C1;
               end if;
               Par := Resolve_Type_Mark (Sub);
               if Node_Valid (Par) then
                  Par := Full_Type_Decl (Base_Type_Decl (Par));
               end if;
            end;
         end if;
         return Par;
      end Next_Derived_Parent;

      procedure Collect_Own_Discs
        (Rec_Full : Node_Id;
         Defs     : out Node_Vecs.Vector;
         Types    : out Node_Vecs.Vector)
      is
         TR : constant Node_Rec := Get_Node (Rec_Full);
      begin
         Defs.Clear;
         Types.Clear;
         if Node_Valid (TR.C1) and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part then
            for DI in 1 .. List_Length (Get_Node (TR.C1).L1) loop
               declare
                  DS : constant Node_Id := List_Item (Get_Node (TR.C1).L1, DI);
                  DT : constant Node_Id := Resolve_Type_Mark (Get_Node (DS).C1);
               begin
                  for NI in 1 .. List_Length (Get_Node (DS).L1) loop
                     Defs.Append (List_Item (Get_Node (DS).L1, NI));
                     Types.Append (DT);
                  end loop;
               end;
            end loop;
         end if;
      end Collect_Own_Discs;

      procedure Copy_Disc_Field
        (S_Rec, S_Def : Node_Id;
         D_Rec, D_Def : Node_Id;
         Disc_T       : Node_Id)
      is
         SKey : constant Unsigned_64 := Make_Pair_Key (S_Rec, S_Def);
         DKey : constant Unsigned_64 := Make_Pair_Key (D_Rec, D_Def);
      begin
         if (S_Rec = D_Rec and then S_Def = D_Def)
           or else not Node_Valid (Disc_T)
           or else not Ctx.Fields.Contains (SKey)
           or else not Ctx.Fields.Contains (DKey)
         then
            return;
         end if;
         declare
            SFE : constant Field_Entry := Ctx.Fields.Element (SKey);
            DFE : constant Field_Entry := Ctx.Fields.Element (DKey);
            DTI : constant Type_Info   := Get_Type_Info (Ctx, Disc_T);
            SP  : constant String      := Elem_Storage_Pir_Type (Ctx, DTI);
            Aln : constant Positive    := Natural'Max (1, Elem_Storage_Align (DTI));
            SFP : constant String      := Pir_Emit.Next_Reg (Ctx.E, "dsfp");
            DFP : constant String      := Pir_Emit.Next_Reg (Ctx.E, "ddfp");
            Val : constant String      := Pir_Emit.Next_Reg (Ctx.E, "dsv");
         begin
            if SFE.Byte_Offset = 0 then
               Pir_Emit.Emit_Inst (Ctx.E, SFP & " = ptr_add.i64 " & Src_Ptr & ", 0");
            else
               Pir_Emit.Emit_Inst (Ctx.E, SFP & " = ptr_add.i64 " & Src_Ptr & ", " & Pir_Emit.Img (SFE.Byte_Offset));
            end if;
            if DFE.Byte_Offset = 0 then
               Pir_Emit.Emit_Inst (Ctx.E, DFP & " = ptr_add.i64 " & Dst_Ptr & ", 0");
            else
               Pir_Emit.Emit_Inst (Ctx.E, DFP & " = ptr_add.i64 " & Dst_Ptr & ", " & Pir_Emit.Img (DFE.Byte_Offset));
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, Val & " = load." & SP & " " & SFP & ", align " & Pir_Emit.Img (Aln));
            Pir_Emit.Emit_Inst (Ctx.E, "store." & SP & " " & Val & ", " & DFP & ", align " & Pir_Emit.Img (Aln));
         end;
      end Copy_Disc_Field;

      procedure Walk_Shared_Discs (Chain_Start : Node_Id) is
         Cur : Node_Id := Chain_Start;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            declare
               Defs, Types : Node_Vecs.Vector;
               Par         : Node_Id;
            begin
               Collect_Own_Discs (Cur, Defs, Types);
               for I in 1 .. Natural (Defs.Length) loop
                  Copy_Disc_Field (Src_Full, Defs.Element (I), Dst_Full, Defs.Element (I), Types.Element (I));
               end loop;
               Par := Next_Derived_Parent (Cur);
               exit when not Node_Valid (Par) or else Par = Cur;
               Cur := Par;
            end;
         end loop;
      end Walk_Shared_Discs;

      procedure Walk_Derived_Map (Derived_Start : Node_Id; Src_Is_Derived : Boolean) is
         Cur : Node_Id := Derived_Start;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Cur);
            declare
               TR  : constant Node_Rec := Get_Node (Cur);
               Par : constant Node_Id  := Next_Derived_Parent (Cur);
            begin
               if Node_Valid (Par) and then Par /= Cur
                 and then Node_Valid (TR.C2)
                 and then Get_Node (TR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (TR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (TR.C2).C1)
                 and then Get_Node (Get_Node (TR.C2).C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Get_Node (TR.C2).C1).C2)
                 and then Get_Node (Get_Node (Get_Node (TR.C2).C1).C2).Constraint_Kind = A_Discriminant_Constraint
               then
                  declare
                     DC        : constant Node_Id    := Get_Node (Get_Node (TR.C2).C1).C2;
                     Assocs    : constant List_Slice := Get_Node (DC).L1;
                     Par_Defs  : Node_Vecs.Vector;
                     Par_Types : Node_Vecs.Vector;
                     Cur_Defs  : Node_Vecs.Vector;
                     Cur_Types : Node_Vecs.Vector;
                  begin
                     Collect_Own_Discs (Par, Par_Defs, Par_Types);
                     Collect_Own_Discs (Cur, Cur_Defs, Cur_Types);
                     for AI in 1 .. List_Length (Assocs) loop
                        declare
                           Assoc : constant Node_Id  := List_Item (Assocs, AI);
                           AR    : constant Node_Rec := Get_Node (Assoc);
                           Expr  : Node_Id := (if AR.Elem_Kind = An_Association then AR.C2 else Assoc);
                           P_Idx : Natural := 0;
                           D_Idx : Natural := 0;
                        begin
                           if AR.Elem_Kind = An_Association
                             and then (List_Length (AR.L1) >= 1 or else Node_Valid (AR.C1))
                           then
                              declare
                                 Sel : constant Node_Id :=
                                   (if List_Length (AR.L1) >= 1 then List_Item (AR.L1, 1) else AR.C1);
                                 Nm  : constant String := To_Lower (Name_Text (Get_Node (Sel).Name));
                              begin
                                 for PI in 1 .. Natural (Par_Defs.Length) loop
                                    if To_Lower (Name_Text (Get_Node (Par_Defs.Element (PI)).Name)) = Nm then
                                       P_Idx := PI;
                                       exit;
                                    end if;
                                 end loop;
                              end;
                           elsif AI <= Natural (Par_Defs.Length) then
                              P_Idx := AI;
                           end if;

                           while Node_Valid (Expr)
                             and then Get_Node (Expr).Elem_Kind = An_Expression
                             and then Get_Node (Expr).Expr_Kind = A_Parenthesized_Expression
                           loop
                              Expr := Get_Node (Expr).C1;
                           end loop;

                           if P_Idx > 0 and then Node_Valid (Expr) then
                              if Get_Node (Expr).Elem_Kind = An_Expression
                                and then Get_Node (Expr).Expr_Kind = An_Identifier
                              then
                                 declare
                                    EDef : constant Node_Id := Get_Node (Expr).Sem_Def;
                                    ENm  : constant String  := To_Lower (Name_Text (Get_Node (Expr).Name));
                                 begin
                                    for CI in 1 .. Natural (Cur_Defs.Length) loop
                                       if (Node_Valid (EDef) and then EDef = Cur_Defs.Element (CI))
                                         or else To_Lower (Name_Text (Get_Node (Cur_Defs.Element (CI)).Name)) = ENm
                                       then
                                          D_Idx := CI;
                                          exit;
                                       end if;
                                    end loop;
                                 end;
                              end if;

                              if D_Idx > 0 then
                                 if Src_Is_Derived then
                                    Copy_Disc_Field
                                      (Src_Full, Cur_Defs.Element (D_Idx),
                                       Dst_Full, Par_Defs.Element (P_Idx),
                                       Par_Types.Element (P_Idx));
                                 else
                                    Copy_Disc_Field
                                      (Src_Full, Par_Defs.Element (P_Idx),
                                       Dst_Full, Cur_Defs.Element (D_Idx),
                                       Par_Types.Element (P_Idx));
                                 end if;
                              elsif not Src_Is_Derived and then Ctx.Enable_Checks then
                                 -- Fixed discriminant constraint on derived type: check value matches (RM 4.6(51))
                                 declare
                                    Par_D : constant Node_Id     := Par_Defs.Element (P_Idx);
                                    Par_T : constant Node_Id     := Par_Types.Element (P_Idx);
                                    SKey  : constant Unsigned_64 := Make_Pair_Key (Src_Full, Par_D);
                                 begin
                                    if Node_Valid (Par_T) and then Ctx.Fields.Contains (SKey) then
                                       declare
                                          SFE  : constant Field_Entry := Ctx.Fields.Element (SKey);
                                          DTI  : constant Type_Info   := Get_Type_Info (Ctx, Par_T);
                                          SP   : constant String      := Elem_Storage_Pir_Type (Ctx, DTI);
                                          Aln  : constant Positive    := Natural'Max (1, Elem_Storage_Align (DTI));
                                          SFP  : constant String      := Pir_Emit.Next_Reg (Ctx.E, "dcp");
                                          ActV : constant String      := Pir_Emit.Next_Reg (Ctx.E, "dca");
                                          ExpV : constant Expr_Val    := Emit_Expr (Ctx, Expr, Par_T);
                                          E64  : constant String      :=
                                            Emit_Widen_To_I64 (Ctx, To_String (ExpV.Reg), To_String (ExpV.Pir_Type), DTI.Is_Unsigned);
                                          Neq  : constant String      := Pir_Emit.Next_Reg (Ctx.E, "dcne");
                                       begin
                                          if SFE.Byte_Offset = 0 then
                                             Pir_Emit.Emit_Inst (Ctx.E, SFP & " = ptr_add.i64 " & Src_Ptr & ", 0");
                                          else
                                             Pir_Emit.Emit_Inst (Ctx.E, SFP & " = ptr_add.i64 " & Src_Ptr & ", " & Pir_Emit.Img (SFE.Byte_Offset));
                                          end if;
                                          Pir_Emit.Emit_Inst (Ctx.E, ActV & " = load." & SP & " " & SFP & ", align " & Pir_Emit.Img (Aln));
                                          declare
                                             AV64 : constant String := Emit_Widen_To_I64 (Ctx, ActV, SP, DTI.Is_Unsigned);
                                          begin
                                             Pir_Emit.Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & AV64 & ", " & E64);
                                             Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                          end;
                                       end;
                                    end if;
                                 end;
                              end if;
                           end if;
                        end;
                     end loop;
                  end;
               end if;
               exit when not Node_Valid (Par) or else Par = Cur;
               Cur := Par;
            end;
         end loop;
      end Walk_Derived_Map;
   begin
      if not Node_Valid (Src_Full) or else not Node_Valid (Dst_Full) then
         return;
      end if;
      if Only_Flatten_Src then
         Walk_Derived_Map (Src_Full, Src_Is_Derived => True);
      else
         Walk_Shared_Discs (Src_Full);
         Walk_Derived_Map (Dst_Full, Src_Is_Derived => False);
         Walk_Derived_Map (Src_Full, Src_Is_Derived => True);
      end if;
   end Emit_Sync_Derived_Record_Discs;

   procedure Marshal_Arguments
     (Ctx             : in out Context;
      Formals         : Formal_Vecs.Vector;
      Is_C_ABI        : Boolean;
      Args_Buf        : in out Unbounded_String;
      Has_Args        : in out Boolean;
      Copy_Outs       : out Call_CopyOut_Vecs.Vector;
      Ctrl_Ptrs       : out Str_Vecs.Vector;
      Callee_Body_Lvl : Natural := 0;
      Ctrl_T          : Node_Id := Nil_Node_Id;
      Is_Disp_Call    : Boolean := False;
      Inherit_Amb_Tag : String  := "")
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

      function Clamp_Static_Level (Lvl : Natural) return String is
      begin
         if Callee_Body_Lvl > 0 and then Lvl > Callee_Body_Lvl then
            return Pir_Emit.Img (Callee_Body_Lvl);
         end if;
         return Pir_Emit.Img (Lvl);
      end Clamp_Static_Level;

      function Clamp_Dynamic_Level (Reg : String) return String is
      begin
         if Callee_Body_Lvl > 0 then
            declare
               Cap : constant String := Emit_Int_Const (Ctx, Integer_64 (Callee_Body_Lvl), "i32", "aclp");
               Res : constant String := Pir_Emit.Next_Reg (Ctx.E, "aclm");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = min_s.i32 " & Reg & ", " & Cap);
               return Res;
            end;
         end if;
         return Reg;
      end Clamp_Dynamic_Level;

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
               if ER.Expr_Kind = A_Null_Literal then
                  -- RM 4.6(48): null passes any accessibility check
                  return "0";
               elsif ER.Expr_Kind in An_Allocation_From_Subtype
                                   | An_Allocation_From_Qualified_Expression
               then
                  -- RM 3.10.2(14): An anonymous allocator for an access parameter has
                  -- the accessibility level of the execution of the called subprogram
                  -- (deeper than the enclosing master of the call).
                  return Clamp_Static_Level (Accessibility_Level (E) + 1);
               elsif ER.Expr_Kind = An_Attribute_Reference then
                  -- RM 13.10(3): 'Unchecked_Access omits accessibility checks.
                  if Asis."=" (ER.Attr_Kind, Asis.An_Unchecked_Access_Attribute) then
                     return "0";
                  end if;
                  -- RM 3.10.2(7),(9),(11),(13): X'Access has the accessibility level of view X;
                  -- if X dereferences an access parameter (Y.all'Access / Y.Comp'Access)
                  -- or renames such a dereference (Ren'Access where Ren renames Y.all),
                  -- propagate Y's dynamic accessibility level register!
                  -- If X dereferences (explicitly or implicitly) a named access value (e.g.
                  -- Ptr.all'Access or Y.Ptr_Field.Comp'Access), stop peeling at the dereferenced
                  -- prefix so we fall through to Accessibility_Level(ER.C1) = level(Acc_T).
                  declare
                     Pfx : Node_Id := Unwrap_Parens (ER.C1);
                  begin
                     for Ren_Step in 1 .. 8 loop
                        while Node_Valid (Pfx) and then Get_Node (Pfx).Elem_Kind = An_Expression loop
                           declare
                              PR : constant Node_Rec := Get_Node (Pfx);
                           begin
                              if PR.Expr_Kind in An_Indexed_Component | A_Slice and then Node_Valid (PR.C1) then
                                 declare
                                    PT : constant Node_Id := Get_Node (PR.C1).Sem_Type;
                                 begin
                                    Pfx := Unwrap_Parens (PR.C1);
                                    exit when Node_Valid (PT) and then Is_Access (PT);
                                 end;
                              elsif PR.Expr_Kind = A_Type_Conversion and then Node_Valid (PR.C2) then
                                 Pfx := Unwrap_Parens (PR.C2);
                              elsif PR.Expr_Kind = A_Selected_Component and then Node_Valid (PR.C1) then
                                 declare
                                    PD : constant Node_Id := Get_Node (PR.C1).Sem_Decl;
                                    PT : constant Node_Id := Get_Node (PR.C1).Sem_Type;
                                 begin
                                    exit when Node_Valid (PD)
                                      and then Get_Node (PD).Decl_Kind in A_Package_Declaration
                                                                        | A_Package_Renaming_Declaration
                                                                        | A_Package_Instantiation;
                                    Pfx := Unwrap_Parens (PR.C1);
                                    exit when Node_Valid (PT) and then Is_Access (PT);
                                 end;
                              elsif PR.Expr_Kind = An_Explicit_Dereference and then Node_Valid (PR.C1) then
                                 Pfx := Unwrap_Parens (PR.C1);
                                 exit;
                              else
                                 exit;
                              end if;
                           end;
                        end loop;
                        declare
                           Def : constant Node_Id := Expr_Def_Node (Pfx);
                        begin
                           if Node_Valid (Def) and then Ctx.Vars.Contains (Def) then
                              declare
                                 VI : constant Var_Info := Ctx.Vars.Element (Def);
                              begin
                                 if Length (VI.Acc_Level_Reg) > 0 then
                                    return Clamp_Dynamic_Level (To_String (VI.Acc_Level_Reg));
                                 end if;
                              end;
                           end if;
                           if Node_Valid (Def) then
                              declare
                                 Decl_N : constant Node_Id := Decl_Of_Def_Name (Def);
                              begin
                                 if Node_Valid (Decl_N)
                                   and then Get_Node (Decl_N).Elem_Kind = A_Declaration
                                   and then Get_Node (Decl_N).Decl_Kind = An_Object_Renaming_Declaration
                                   and then Node_Valid (Get_Node (Decl_N).C2)
                                 then
                                    Pfx := Unwrap_Parens (Get_Node (Decl_N).C2);
                                 else
                                    exit;
                                 end if;
                              end;
                           else
                              exit;
                           end if;
                        end;
                     end loop;
                  end;
                  return Clamp_Static_Level (Accessibility_Level (ER.C1));
               end if;
            end if;
         end;
         -- Access parameter passed directly (RM 3.10.2(13)): propagate its dynamic level.
         -- Note: a type conversion Acc_T(X) to a named access type Acc_T has the accessibility
         -- level of Acc_T (RM 3.10.2(9)), NOT X's dynamic level, so do NOT unwrap conversions!
         declare
            Def : constant Node_Id := Expr_Def_Node (E);
         begin
            if Node_Valid (Def) and then Ctx.Vars.Contains (Def) then
               declare
                  VI : constant Var_Info := Ctx.Vars.Element (Def);
               begin
                  if Length (VI.Acc_Level_Reg) > 0 then
                     return Clamp_Dynamic_Level (To_String (VI.Acc_Level_Reg));
                  end if;
               end;
            end if;
         end;
         -- Named access expression: use the actual expression's own access type first
         declare
            ET : constant Node_Id := Get_Node (E).Sem_Type;
         begin
            if Node_Valid (ET) and then Is_Access (ET) then
               return Clamp_Static_Level (Accessibility_Level (Base_Type_Decl (ET)));
            end if;
         end;
         if Node_Valid (AV.Ada_Type) and then Is_Access (AV.Ada_Type) then
            return Clamp_Static_Level (Accessibility_Level (Base_Type_Decl (AV.Ada_Type)));
         end if;
         return "0";
      end Eval_Access_Level_I32;

      function Subtype_Ind_Is_Constrained (Sub_N : Node_Id) return Boolean is
         Cur : Node_Id := Sub_N;
      begin
         if not Node_Valid (Cur) then
            return False;
         end if;
         if Get_Node (Cur).Elem_Kind = A_Definition
           and then Get_Node (Cur).Def_Kind = A_Component_Definition
           and then Node_Valid (Get_Node (Cur).C1)
         then
            Cur := Get_Node (Cur).C1;
         end if;
         if Get_Node (Cur).Elem_Kind = A_Definition
           and then Get_Node (Cur).Def_Kind = A_Subtype_Indication
         then
            if Node_Valid (Get_Node (Cur).C2) then
               return True;
            end if;
            if Node_Valid (Get_Node (Cur).C1) then
               declare
                  MT : constant Node_Id := Resolve_Type_Mark (Get_Node (Cur).C1);
               begin
                  return Node_Valid (MT) and then not Is_Unconstrained (MT);
               end;
            end if;
            return False;
         end if;
         declare
            MT : constant Node_Id := Resolve_Type_Mark (Cur);
         begin
            return Node_Valid (MT) and then not Is_Unconstrained (MT);
         end;
      end Subtype_Ind_Is_Constrained;

      function Eval_Constrained_I8 (Act_E : Node_Id; Depth : Natural := 0) return String is
         E : constant Node_Id := Unwrap_Parens (Act_E);
      begin
         if not Node_Valid (E) or else Depth > 8 then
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
              and then ER.Expr_Kind = An_Indexed_Component
              and then Node_Valid (ER.C1)
            then
               -- RM 3.7.2(3): An array component is constrained iff the array's component
               -- subtype is constrained (including inline constraints like `array (1..10) of Rec(4)`).
               declare
                  Pfx   : constant Node_Id := Unwrap_Parens (ER.C1);
                  TDef  : Node_Id := Nil_Node_Id;
                  Pfx_T : Node_Id := (if Node_Valid (Pfx) then Get_Node (Pfx).Sem_Type else Nil_Node_Id);
               begin
                  if Node_Valid (Pfx) then
                     declare
                        PDef : constant Node_Id := Expr_Def_Node (Pfx);
                        PDec : constant Node_Id := (if Node_Valid (PDef) then Decl_Of_Def_Name (PDef) else Nil_Node_Id);
                     begin
                        if Node_Valid (PDec)
                          and then Get_Node (PDec).Decl_Kind in A_Variable_Declaration | A_Constant_Declaration
                          and then Node_Valid (Get_Node (PDec).C1)
                          and then Get_Node (Get_Node (PDec).C1).Elem_Kind = A_Definition
                          and then Get_Node (Get_Node (PDec).C1).Def_Kind = A_Type_Definition
                        then
                           TDef := Get_Node (PDec).C1;
                        end if;
                     end;
                  end if;
                  if not Node_Valid (TDef) and then Node_Valid (Pfx_T) then
                     if Is_Access_To_Object (Pfx_T) then
                        Pfx_T := Designated_Type (Pfx_T);
                     end if;
                     if Node_Valid (Pfx_T) then
                        declare
                           FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Pfx_T));
                        begin
                           if Node_Valid (FT) then
                              if Get_Node (FT).Elem_Kind = A_Declaration and then Node_Valid (Get_Node (FT).C2) then
                                 TDef := Get_Node (FT).C2;
                              elsif Get_Node (FT).Elem_Kind = A_Definition
                                and then Get_Node (FT).Def_Kind = A_Type_Definition
                              then
                                 TDef := FT;
                              end if;
                           end if;
                        end;
                     end if;
                  end if;
                  if Node_Valid (TDef)
                    and then Get_Node (TDef).Elem_Kind = A_Definition
                    and then Get_Node (TDef).Def_Kind = A_Type_Definition
                    and then Get_Node (TDef).Type_Kind in
                      A_Constrained_Array_Definition | An_Unconstrained_Array_Definition
                    and then Node_Valid (Get_Node (TDef).C1)
                  then
                     if Subtype_Ind_Is_Constrained (Get_Node (TDef).C1) then
                        return "1";
                     end if;
                     return "0";
                  end if;
               end;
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
                                 if DR.Decl_Kind = A_Constant_Declaration then
                                    return "1";
                                 elsif DR.Decl_Kind = A_Component_Declaration then
                                    return (if Subtype_Ind_Is_Constrained (DR.C1) then "1" else "0");
                                 elsif DR.Decl_Kind = An_Object_Renaming_Declaration
                                   and then Node_Valid (DR.C2)
                                 then
                                    return Eval_Constrained_I8 (DR.C2, Depth + 1);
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
                  elsif Node_Valid (Def) and then ER.Expr_Kind = A_Selected_Component then
                     declare
                        Decl_N : constant Node_Id := Decl_Of_Def_Name (Def);
                     begin
                        if Node_Valid (Decl_N)
                          and then Get_Node (Decl_N).Elem_Kind = A_Declaration
                          and then Get_Node (Decl_N).Decl_Kind = A_Component_Declaration
                        then
                           return (if Subtype_Ind_Is_Constrained (Get_Node (Decl_N).C1) then "1" else "0");
                        end if;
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
      N_Formals : constant Natural := Natural (Formals.Length);
      Saved_Amb : constant Unbounded_String := Ambient_Disp_Tag;
      Local_Amb : Unbounded_String := To_Unbounded_String (Inherit_Amb_Tag);
   begin
      Copy_Outs.Clear;
      Ctrl_Ptrs.Clear;

      declare
         Pre_Vals      : array (1 .. N_Formals) of Expr_Val;
         Has_Pre       : array (1 .. N_Formals) of Boolean := (others => False);
         Has_Indet     : Boolean := False;
         Has_Non_Indet : Boolean := False;
      begin
         -- RM 3.9.2(17)-(19): When a dispatching call has both dynamically-tagged and
         -- tag-indeterminate controlling operands, pre-evaluate dynamically-tagged
         -- controlling operands first to determine the controlling tag to propagate.
         if Is_Disp_Call and then Node_Valid (Ctrl_T) then
            for K in 1 .. N_Formals loop
               declare
                  FP    : constant Formal_Param := Formals.Element (K);
                  Act_E : constant Node_Id := Effective_Actual (FP);
               begin
                  if Formal_Is_Controlling (FP, Ctrl_T) then
                     if Is_Tag_Indet_Expr (Ctx, Act_E, Ctrl_T) then
                        Has_Indet := True;
                     else
                        Has_Non_Indet := True;
                     end if;
                  end if;
               end;
            end loop;
            if Has_Indet and then Has_Non_Indet then
               Ambient_Disp_Tag := Null_Unbounded_String;
               for K in 1 .. N_Formals loop
                  declare
                     FP    : constant Formal_Param := Formals.Element (K);
                     Act_E : constant Node_Id := Effective_Actual (FP);
                     Is_O  : constant Boolean := FP.Mode in An_Out_Mode | An_In_Out_Mode;
                  begin
                     if Formal_Is_Controlling (FP, Ctrl_T)
                       and then not Is_Tag_Indet_Expr (Ctx, Act_E, Ctrl_T)
                     then
                        if FP.Is_Access then
                           Pre_Vals (K) := Emit_Expr (Ctx, Act_E, FP.Param_Type);
                           if not Is_C_ABI then
                              Emit_Null_Check (Ctx, To_String (Pre_Vals (K).Reg));
                           end if;
                        else
                           Pre_Vals (K) :=
                             (if Is_O then Emit_LValue (Ctx, Act_E) else Emit_Expr (Ctx, Act_E, FP.Param_Type));
                        end if;
                        Has_Pre (K) := True;
                        if Length (Local_Amb) = 0 and then Length (Pre_Vals (K).Reg) > 0 then
                           declare
                              DT_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "ambt");
                           begin
                              Pir_Emit.Emit_Inst
                                (Ctx.E, DT_R & " = load.ptr " & To_String (Pre_Vals (K).Reg) & ", align 8");
                              Local_Amb := To_Unbounded_String (DT_R);
                           end;
                        end if;
                     end if;
                  end;
               end loop;
            end if;
         end if;

         for K in 1 .. N_Formals loop
         declare
            FP          : constant Formal_Param := Formals.Element (K);
            Act_E       : constant Node_Id := Effective_Actual (FP);
            FTI         : constant Type_Info := Get_Type_Info (Ctx, FP.Param_Type);
            Is_O        : constant Boolean := FP.Mode in An_Out_Mode | An_In_Out_Mode;
            Is_Ctrl_F   : constant Boolean := Formal_Is_Controlling (FP, Ctrl_T);
            Is_Mut_Disc : constant Boolean :=
              not Is_C_ABI
              and then not FP.Is_Access
              and then Is_O
              and then FTI.Kind = TK_Record
              and then (Has_Defaulted_Discriminants (FP.Param_Type) or else FP.Target_Mut_Disc);
         begin
            if Length (Local_Amb) > 0 and then Is_Ctrl_F and then Is_Tag_Indet_Expr (Ctx, Act_E, Ctrl_T) then
               Ambient_Disp_Tag := Local_Amb;
            else
               Ambient_Disp_Tag := Null_Unbounded_String;
            end if;

            if FP.Is_Access then
               -- Anonymous access parameter: pass pointer + hidden i32 accessibility level.
               -- RM 3.10(13), 6.4.1(13), 3.9.2(20): Ada 95 anonymous access parameters exclude null.
               declare
                  AV : constant Expr_Val :=
                    (if Has_Pre (K) then Pre_Vals (K) else Emit_Expr (Ctx, Act_E, FP.Param_Type));
               begin
                  if not Has_Pre (K) and then not Is_C_ABI then
                     Emit_Null_Check (Ctx, To_String (AV.Reg));
                  end if;
                  Append_Arg (To_String (AV.Reg));
                  if not Is_C_ABI then
                     Append_Arg (Eval_Access_Level_I32 (Act_E, AV));
                  end if;
                  if Is_Ctrl_F then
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
                        -- RM 6.4.1(13): For a dynamically-constrained formal array subtype,
                        -- verify matching dimension lengths before call and slide bounds to formal subtype!
                        if FTI.Kind = TK_Constrained_Array and then FTI.Is_Dynamic then
                           declare
                              Tgt_V : Expr_Val;
                           begin
                              Tgt_V.Kind     := EK_Addr;
                              Tgt_V.Ada_Type := FP.Param_Type;
                              Tgt_V.NDims    := ND;
                              for D in 1 .. ND loop
                                 A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Tgt_V, D, Tgt_V.First_Regs (D), Tgt_V.Last_Regs (D));
                              end loop;
                              A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Tgt_V, AV, ND);
                              F_Arr := Tgt_V.First_Regs;
                              L_Arr := Tgt_V.Last_Regs;
                           end;
                        end if;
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
                     -- Callee binds TK_Task formals as VK_Param_Ptr (address of Task_Handle slot).
                     -- If Emit_Expr produced the handle value directly (EK_Scalar), spill to a slot.
                     if AV.Kind = EK_Scalar then
                        declare
                           TSlot : constant String := Pir_Emit.Next_Reg (Ctx.E, "targ");
                        begin
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, TSlot & " = alloca ptr, align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.ptr " & To_String (AV.Reg) & ", " & TSlot & ", align 8");
                           Append_Arg (TSlot);
                        end;
                     else
                        Append_Arg (To_String (AV.Reg));
                     end if;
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
                                 -- Synchronize inherited & corresponding derived discriminants (RM 3.7(18), 4.6(51))!
                                 Emit_Sync_Derived_Record_Discs
                                   (Ctx, Tmp, FP.Param_Type, To_String (LV.Reg), LV.Ada_Type);
                                 Append_Arg (Tmp);
                                 if Is_Mut_Disc then
                                    declare
                                       Has_Con_Conv : Boolean := False;
                                    begin
                                       for CI in 1 .. Natural (Conv_Chain.Length) loop
                                          declare
                                             CT : constant Node_Id := Conv_Chain.Element (CI);
                                          begin
                                             -- RM 4.6(54/1) (DR 8652/0017): view conversion is constrained
                                             -- if any target subtype in the chain is constrained or indefinite!
                                             if Node_Valid (CT)
                                               and then (not Is_Unconstrained (CT)
                                                         or else not Has_Defaulted_Discriminants (CT))
                                             then
                                                Has_Con_Conv := True;
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                       if Has_Con_Conv or else (FP.Target_Mut_Disc and then not Has_Defaulted_Discriminants (FP.Param_Type)) then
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
                          (if Has_Pre (K) then Pre_Vals (K)
                           elsif Is_O then Emit_LValue (Ctx, Act_E)
                           else Emit_Expr (Ctx, Act_E, FP.Param_Type));

                        function Actual_Is_Named_Agg_No_Others (E : Node_Id) return Boolean is
                           Cur : Node_Id := E;
                        begin
                           while Node_Valid (Cur)
                             and then Get_Node (Cur).Elem_Kind = An_Expression
                             and then Get_Node (Cur).Expr_Kind = A_Parenthesized_Expression
                           loop
                              Cur := Get_Node (Cur).C1;
                           end loop;
                           if not Node_Valid (Cur)
                             or else Get_Node (Cur).Elem_Kind /= An_Expression
                             or else Get_Node (Cur).Expr_Kind /= A_Named_Array_Aggregate
                           then
                              return False;
                           end if;
                           declare
                              Assocs : constant List_Slice := Get_Node (Cur).L1;
                           begin
                              for K in 1 .. List_Length (Assocs) loop
                                 declare
                                    AR : constant Node_Rec := Get_Node (List_Item (Assocs, K));
                                 begin
                                    for C in 1 .. List_Length (AR.L1) loop
                                       if Get_Node (List_Item (AR.L1, C)).Def_Kind = An_Others_Choice then
                                          return False;
                                       end if;
                                    end loop;
                                 end;
                              end loop;
                           end;
                           return True;
                        end Actual_Is_Named_Agg_No_Others;
                     begin
                        if FTI.Kind = TK_Constrained_Array
                          and then not Is_C_ABI
                          and then Ctx.Enable_Checks
                        then
                           declare
                              ND      : constant Natural := Positive'Max (1, FTI.NDims);
                              Dummy_F : Expr_Val;
                           begin
                              Dummy_F.Ada_Type := FP.Param_Type;
                              Dummy_F.NDims    := ND;
                              if Actual_Is_Named_Agg_No_Others (Act_E) then
                                 for D in 1 .. ND loop
                                    declare
                                       FF, FL, AF, AL : Unbounded_String;
                                       B1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "pbl");
                                       B2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "pbh");
                                       Bd : constant String := Pir_Emit.Next_Reg (Ctx.E, "pbd");
                                    begin
                                       A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy_F, D, FF, FL);
                                       A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, AV, D, AF, AL);
                                       Pir_Emit.Emit_Inst (Ctx.E, B1 & " = cmp_ne.i64 " & To_String (AF) & ", " & To_String (FF));
                                       Pir_Emit.Emit_Inst (Ctx.E, B2 & " = cmp_ne.i64 " & To_String (AL) & ", " & To_String (FL));
                                       Pir_Emit.Emit_Inst (Ctx.E, Bd & " = or.i8 " & B1 & ", " & B2);
                                       Emit_Check_Fail_If (Ctx, Bd, Constraint_Error_Tag (Ctx));
                                    end;
                                 end loop;
                              else
                                 A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Dummy_F, AV, ND);
                              end if;
                           end;
                        elsif FTI.Kind = TK_Record
                          and then not Is_C_ABI
                          and then Ctx.Enable_Checks
                          and then Node_Valid (FP.Param_Type)
                        then
                           -- RM 6.4.1(12)-(13): Check formal record subtype discriminant constraint before call
                           -- (applies to IN, IN OUT, and OUT parameters since discriminants are always read in!)
                           declare
                              DC_Node : Node_Id := Nil_Node_Id;
                              Cur_Sub : Node_Id := FP.Param_Type;
                           begin
                              for Step in 1 .. 16 loop
                                 exit when not Node_Valid (Cur_Sub);
                                 declare
                                    PR : constant Node_Rec := Get_Node (Cur_Sub);
                                 begin
                                    if PR.Elem_Kind = A_Declaration and then PR.Decl_Kind = A_Subtype_Declaration
                                      and then Node_Valid (PR.C2)
                                      and then Get_Node (PR.C2).Def_Kind = A_Subtype_Indication
                                    then
                                       if Node_Valid (Get_Node (PR.C2).C2)
                                         and then Get_Node (Get_Node (PR.C2).C2).Constraint_Kind = A_Discriminant_Constraint
                                       then
                                          DC_Node := Get_Node (PR.C2).C2;
                                          exit;
                                       elsif Node_Valid (Get_Node (PR.C2).C1) then
                                          declare
                                             Next_Sub : constant Node_Id := Resolve_Type_Mark (Get_Node (PR.C2).C1);
                                          begin
                                             exit when not Node_Valid (Next_Sub) or else Next_Sub = Cur_Sub;
                                             Cur_Sub := Next_Sub;
                                          end;
                                       else
                                          exit;
                                       end if;
                                    else
                                       exit;
                                    end if;
                                 end;
                              end loop;
                              if Node_Valid (DC_Node) then
                                 declare
                                    Full_R     : constant Node_Id := Full_Type_Decl (FP.Param_Type);
                                    Disc_Defs  : Node_Vecs.Vector;
                                    Disc_Types : Node_Vecs.Vector;
                                    Probe_R    : constant Node_Id := Full_R;
                                    Assocs     : constant List_Slice := Get_Node (DC_Node).L1;
                                 begin
                                    for Step in 1 .. 16 loop
                                       exit when not Node_Valid (Probe_R);
                                       declare
                                          PPR : constant Node_Rec := Get_Node (Probe_R);
                                       begin
                                          if Node_Valid (PPR.C1)
                                            and then Get_Node (PPR.C1).Def_Kind = A_Known_Discriminant_Part
                                          then
                                             for DI in 1 .. List_Length (Get_Node (PPR.C1).L1) loop
                                                declare
                                                   DS : constant Node_Id := List_Item (Get_Node (PPR.C1).L1, DI);
                                                   DT : constant Node_Id := Resolve_Type_Mark (Get_Node (DS).C1);
                                                begin
                                                   for NI in 1 .. List_Length (Get_Node (DS).L1) loop
                                                      Disc_Defs.Append (List_Item (Get_Node (DS).L1, NI));
                                                      Disc_Types.Append (DT);
                                                   end loop;
                                                end;
                                             end loop;
                                             exit;
                                          end if;
                                          exit;
                                       end;
                                    end loop;

                                    for AI in 1 .. List_Length (Assocs) loop
                                       declare
                                          Assoc : constant Node_Id  := List_Item (Assocs, AI);
                                          AR    : constant Node_Rec := Get_Node (Assoc);
                                          Expr  : constant Node_Id  := (if AR.Elem_Kind = An_Association then AR.C2 else Assoc);
                                          D_Idx : Natural := 0;
                                       begin
                                          if AR.Elem_Kind = An_Association
                                            and then (List_Length (AR.L1) >= 1 or else Node_Valid (AR.C1))
                                          then
                                             declare
                                                Sel : constant Node_Id :=
                                                  (if List_Length (AR.L1) >= 1 then List_Item (AR.L1, 1) else AR.C1);
                                                Nm  : constant String := To_Lower (Name_Text (Get_Node (Sel).Name));
                                             begin
                                                for DI in 1 .. Natural (Disc_Defs.Length) loop
                                                   if To_Lower (Name_Text (Get_Node (Disc_Defs.Element (DI)).Name)) = Nm then
                                                      D_Idx := DI;
                                                      exit;
                                                   end if;
                                                end loop;
                                             end;
                                          elsif AI <= Natural (Disc_Defs.Length) then
                                             D_Idx := AI;
                                          end if;

                                          if D_Idx > 0 then
                                             declare
                                                D_Def  : constant Node_Id := Disc_Defs.Element (D_Idx);
                                                D_Type : constant Node_Id := Disc_Types.Element (D_Idx);
                                                FKey   : constant Unsigned_64 := Make_Pair_Key (Full_R, D_Def);
                                                FE     : Field_Entry;
                                                Has_F  : Boolean := False;
                                             begin
                                                if Ctx.Fields.Contains (FKey) then
                                                   FE    := Ctx.Fields.Element (FKey);
                                                   Has_F := True;
                                                end if;
                                                if Has_F and then Node_Valid (D_Type) then
                                                   declare
                                                      DTI   : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                                                      SP    : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
                                                      Aln   : constant Positive := Natural'Max (1, Elem_Storage_Align (DTI));
                                                      FPtr  : constant String := Pir_Emit.Next_Reg (Ctx.E, "pdp");
                                                      ActR  : constant String := Pir_Emit.Next_Reg (Ctx.E, "pda");
                                                      E64   : Unbounded_String;
                                                      Found_B : Boolean := False;
                                                      BVI   : Var_Info;
                                                      Neq   : constant String := Pir_Emit.Next_Reg (Ctx.E, "pdne");
                                                   begin
                                                      if FE.Byte_Offset = 0 then
                                                         Pir_Emit.Emit_Inst (Ctx.E, FPtr & " = ptr_add.i64 " & To_String (AV.Reg) & ", 0");
                                                      else
                                                         Pir_Emit.Emit_Inst (Ctx.E, FPtr & " = ptr_add.i64 " & To_String (AV.Reg) & ", " & Pir_Emit.Img (FE.Byte_Offset));
                                                      end if;
                                                      Pir_Emit.Emit_Inst (Ctx.E, ActR & " = load." & SP & " " & FPtr & ", align " & Pir_Emit.Img (Aln));
                                                      declare
                                                         A64 : constant String := Emit_Widen_To_I64 (Ctx, ActR, SP, DTI.Is_Unsigned);
                                                      begin
                                                         if Ctx.Vars.Contains (Assoc) then
                                                            BVI     := Ctx.Vars.Element (Assoc);
                                                            Found_B := True;
                                                         end if;
                                                         if Found_B and then BVI.Kind in VK_Local_Alloca | VK_Global then
                                                            declare
                                                               BP : constant String := Emit_Var_Addr (Ctx, BVI);
                                                               P0 : constant String := Pir_Emit.Next_Reg (Ctx.E, "pdbp");
                                                               V0 : constant String := Pir_Emit.Next_Reg (Ctx.E, "pdbv");
                                                            begin
                                                               Pir_Emit.Emit_Inst (Ctx.E, P0 & " = elem_ptr i64, " & BP & ", 0");
                                                               Pir_Emit.Emit_Inst (Ctx.E, V0 & " = load.i64 " & P0 & ", align 8");
                                                               E64 := To_Unbounded_String (V0);
                                                            end;
                                                         elsif Node_Valid (Expr) then
                                                            declare
                                                               ExpV : constant Expr_Val := Emit_Expr (Ctx, Expr, D_Type);
                                                            begin
                                                               E64 := To_Unbounded_String
                                                                 (Emit_Widen_To_I64 (Ctx, To_String (ExpV.Reg), To_String (ExpV.Pir_Type), DTI.Is_Unsigned));
                                                            end;
                                                         end if;
                                                         if Length (E64) > 0 then
                                                            Pir_Emit.Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & A64 & ", " & To_String (E64));
                                                            Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                                         end if;
                                                      end;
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
                        Append_Arg (To_String (AV.Reg));
                        if Is_Mut_Disc then
                           if FP.Target_Mut_Disc and then not Has_Defaulted_Discriminants (FP.Param_Type) then
                              Append_Arg (Emit_Int_Const (Ctx, 1, "i8", "cn"));
                           else
                              Append_Arg (Eval_Constrained_I8 (Act_E));
                           end if;
                        end if;
                        if Is_Ctrl_F then
                           Ctrl_Ptrs.Append (AV.Reg);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
         end loop;
         Ambient_Disp_Tag := Saved_Amb;
      end;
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
                     declare
                        CT : constant Node_Id := CO.Conv_Chain.Element (CI);
                     begin
                        if Node_Valid (CT)
                          and then (not Is_Unconstrained (CT)
                                    or else not Has_Defaulted_Discriminants (CT))
                        then
                           Has_Con_Conv := True;
                           exit;
                        end if;
                     end;
                  end loop;
                  -- Flatten derived discriminants back onto inherited parent discriminant slots
                  -- in CO.Tmp_Addr before Emit_Copy_Composite reads & checks CO.Tmp_Addr!
                  Emit_Sync_Derived_Record_Discs
                    (Ctx, To_String (CO.Tmp_Addr), CO.Src_Type, To_String (CO.Tmp_Addr), CO.Src_Type,
                     Only_Flatten_Src => True);
                  Src_EV.Kind     := EK_Addr;
                  Src_EV.Reg      := CO.Tmp_Addr;
                  Src_EV.Ada_Type := CO.Src_Type;
                  Src_EV.Pir_Type := CO.Src_Pir;
                  Src_EV.Align    := CO.Src_Aln;
                  A95_CG_Expr.Composite.Emit_Copy_Composite
                    (Ctx, To_String (CO.Dst_Addr), Src_EV, CO.Dst_Type,
                     Is_Assign => True, Register_Fin => False,
                     Dst_Constrained => Has_Con_Conv);
                  Emit_Sync_Derived_Record_Discs
                    (Ctx, To_String (CO.Dst_Addr), CO.Dst_Type, To_String (CO.Tmp_Addr), CO.Src_Type);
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
      Info   : Subp_Info := Resolve_Or_Register_Subp (Ctx, Subp_Decl);
      Prot_T : Node_Id;
   begin
      if Length (Info.Thunk_Sym) > 0 then
         return To_String (Info.Thunk_Sym);
      end if;

      -- If subprogram already accepts %__sl or %__prot as parameter 0, no wrapper needed!
      if Info.Needs_SL or else Is_Protected_Op (Info.Decl_Node, Prot_T) then
         Ensure_Extern_Subp (Ctx, Info);
         Info.Thunk_Sym := Info.Pir_Name;
         Ctx.Subps.Include (Info.Decl_Node, Info);
         return To_String (Info.Pir_Name);
      end if;

      declare
         Thunk_Sym  : constant String := "@__ada_thunk_" & Strip_At (To_String (Info.Pir_Name));
         Saved_E    : Pir_Emit.Func_Buffer;
         Snap       : Subp_State_Snapshot;
         Sig_With_SL : constant String := Build_Param_Sig
           (Ctx        => Ctx,
            Decl_Node  => Info.Decl_Node,
            Needs_SL   => True,
            Ret_Comp   => Info.Ret_Composite,
            Ret_Type   => Info.Ret_Type,
            With_Names => True,
            Is_C_ABI   => False);
         Formals    : Formal_Vecs.Vector;
         Fwd_Args   : Unbounded_String;
         First_A    : Boolean := True;
         Ret_Pir    : Unbounded_String := To_Unbounded_String ("void");
         Predef_Nm  : Unbounded_String;
         Predef_Pkg : constant String := Original_Unit_And_Pkg_Path (Info.Decl_Node, Predef_Nm);
         Inlined_CH : Boolean := False;
      begin
         Info.Thunk_Sym := To_Unbounded_String (Thunk_Sym);
         Ctx.Subps.Include (Info.Decl_Node, Info);

         if Info.Is_Function and then not Info.Ret_Composite and then Node_Valid (Info.Ret_Type) then
            declare
               RTI : constant Type_Info := Get_Type_Info (Ctx, Info.Ret_Type);
            begin
               Ret_Pir := (if RTI.Kind = TK_Task then To_Unbounded_String ("ptr") else RTI.Pir_Type);
            end;
         end if;

         Collect_Formals (Get_Node (Info.Decl_Node).L2, Formals);

         -- Predefined Ada.Characters.Handling scalar functions have no separate compiled body;
         -- emit their Latin-1 implementation directly inside the 'Access thunk!
         if Predef_Pkg = "ada.characters.handling"
           and then Info.Is_Function
           and then not Info.Ret_Composite
           and then Natural (Formals.Length) >= 1
           and then (To_String (Predef_Nm) = "to_lower"
                     or else To_String (Predef_Nm) = "to_upper"
                     or else To_String (Predef_Nm) = "to_basic"
                     or else To_String (Predef_Nm) = "is_lower"
                     or else To_String (Predef_Nm) = "is_upper"
                     or else To_String (Predef_Nm) = "is_basic"
                     or else To_String (Predef_Nm) = "is_digit"
                     or else To_String (Predef_Nm) = "is_letter"
                     or else To_String (Predef_Nm) = "is_alphanumeric"
                     or else To_String (Predef_Nm) = "is_hexadecimal_digit"
                     or else To_String (Predef_Nm) = "is_control"
                     or else To_String (Predef_Nm) = "is_graphic"
                     or else To_String (Predef_Nm) = "is_special"
                     or else To_String (Predef_Nm) = "is_iso_646"
                     or else To_String (Predef_Nm) = "to_iso_646"
                     or else To_String (Predef_Nm) = "is_character"
                     or else To_String (Predef_Nm) = "to_character"
                     or else To_String (Predef_Nm) = "to_wide_character")
         then
            declare
               P1_TI : constant Type_Info := Get_Type_Info (Ctx, Formals.Element (1).Param_Type);
            begin
               if P1_TI.Kind = TK_Scalar then
                  declare
                     Sub_Arg : constant String := (if Natural (Formals.Length) >= 2 then "%arg_1" else "32");
                     Op_R    : Unbounded_String;
                  begin
                     Snap := Save_Subp_State (Ctx);
                     Reset_Subp_State (Ctx);
                     Pir_Emit.Begin_Func (Ctx.E, Saved_E, "func " & Thunk_Sym & Sig_With_SL);
                     Op_R := To_Unbounded_String
                       (Emit_Char_Handling_Scalar_Op
                          (Ctx, To_String (Predef_Nm), "%arg_0", To_String (P1_TI.Pir_Type), Sub_Arg, Inlined_CH));
                     pragma Assert (Inlined_CH);
                     Pir_Emit.Emit_Term (Ctx.E, "ret " & To_String (Op_R));
                     Pir_Emit.End_Func (Ctx.E, Saved_E);
                     Restore_Subp_State (Ctx, Snap);
                     return Thunk_Sym;
                  end;
               end if;
            end;
         end if;

         Ensure_Extern_Subp (Ctx, Info);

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
           and then (Get_Node (Prefix_Node).Expr_Kind = A_Function_Call
                     or else not Node_Valid (Callee_Decl)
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

      -- =====================================================================
      -- Category 1b: Direct Evaluation of Renamed / Generic-Formal Attributes
      --              (RM 8.5.4(7), 12.6(10): e.g. F1 renames Weekday'Image,
      --               IM renames T'Image, PRED renames TT'Pred)
      -- =====================================================================
      declare
         Ren_Cur : Node_Id := Callee_Decl;
         Attr_N  : Node_Id := Nil_Node_Id;
         Pfx_T   : Node_Id := Nil_Node_Id;
      begin
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Ren_Cur);
            declare
               RR : constant Node_Rec := Get_Node (Ren_Cur);
            begin
               if RR.Elem_Kind = A_Declaration
                 and then RR.Decl_Kind in A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration
               then
                  if Node_Valid (RR.C2)
                    and then Get_Node (RR.C2).Elem_Kind = An_Expression
                    and then Get_Node (RR.C2).Expr_Kind = An_Attribute_Reference
                  then
                     Attr_N := RR.C2;
                     Pfx_T  := RR.Sem_Decl;
                     exit;
                  elsif Node_Valid (RR.Sem_Decl) and then RR.Sem_Decl /= Ren_Cur then
                     Ren_Cur := RR.Sem_Decl;
                  else
                     exit;
                  end if;
               else
                  exit;
               end if;
            end;
         end loop;

         if Node_Valid (Attr_N) then
            declare
               Formals  : Formal_Vecs.Vector;
               Arg_List : Node_Vecs.Vector;
               AR       : Node_Rec := Get_Node (Attr_N);
               Syn_Attr : Node_Id;
               Ret_T    : Node_Id :=
                 (if Is_Func and then Node_Valid (CR.Sem_Type) then CR.Sem_Type
                  elsif Is_Func then Get_Node (Callee_Decl).Sem_Type
                  else Nil_Node_Id);
            begin
               Collect_Formals (Get_Node (Callee_Decl).L2, Formals);
               Bind_Actuals (Formals, Actuals);
               for K in 1 .. Natural (Formals.Length) loop
                  declare
                     AE : constant Node_Id := Effective_Actual (Formals.Element (K));
                  begin
                     if Node_Valid (AE) then
                        Arg_List.Append (AE);
                     end if;
                  end;
               end loop;

               -- If the attribute renaming came from a generic instantiation, Pfx_T holds
               -- the concrete substituted prefix type (e.g. CH / Weekday instead of formal T).
               if Node_Valid (Pfx_T)
                 and then Get_Node (Pfx_T).Elem_Kind = A_Declaration
                 and then Get_Node (Pfx_T).Decl_Kind in Asis.A_Type_Declaration | A_Subtype_Declaration
                 and then not (Node_Valid (AR.C1)
                               and then Get_Node (AR.C1).Elem_Kind = An_Expression
                               and then Get_Node (AR.C1).Expr_Kind = An_Attribute_Reference)
               then
                  declare
                     PDN : constant Node_Id := First_Def_Name (Pfx_T);
                  begin
                     if Node_Valid (PDN) then
                        declare
                           Pfx_N : constant Node_Id := New_Node (AR.Unit, An_Expression);
                           Pfx_R : Node_Rec;
                        begin
                           Pfx_R.Id        := Pfx_N;
                           Pfx_R.Unit      := AR.Unit;
                           Pfx_R.Elem_Kind := An_Expression;
                           Pfx_R.Expr_Kind := An_Identifier;
                           Pfx_R.Name      := Get_Node (PDN).Name;
                           Pfx_R.Sem_Def   := PDN;
                           Pfx_R.Sem_Decl  := Pfx_T;
                           Pfx_R.Sem_Type  := Pfx_T;
                           Set_Node (Pfx_N, Pfx_R);
                           AR.C1 := Pfx_N;
                        end;
                     end if;
                  end;
               end if;

               if Is_Func and then Node_Valid (Ret_T) then
                  declare
                     BT : constant Node_Id := Base_Type_Decl (Ret_T);
                  begin
                     if Node_Valid (BT) then
                        Ret_T := BT;
                     end if;
                  end;
               end if;

               Syn_Attr := New_Node (AR.Unit, An_Expression);
               AR.Id       := Syn_Attr;
               AR.L1       := Make_List (Arg_List);
               AR.Sem_Type := Ret_T;
               Set_Node (Syn_Attr, AR);

               if Is_Func then
                  return A95_CG_Expr.Attrs.Emit_Attribute (Ctx, Syn_Attr, Target_Type => Ret_T);
               else
                  A95_CG_Expr.Attrs.Emit_Attribute_Call_Stmt (Ctx, Syn_Attr, AR.L1);
                  return Res;
               end if;
            end;
         end if;
      end;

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

         -- If unwinding reached an enumeration/character literal (e.g., generic formal function
         -- instantiated with an enum literal or function renaming an enum/char literal), emit
         -- its representation constant directly instead of calling a nonexistent function!
         if Is_Func and then Node_Valid (Probe) then
            declare
               P_Rec : constant Node_Rec := Get_Node (Probe);
               EDef  : Node_Id := Nil_Node_Id;
            begin
               if P_Rec.Elem_Kind = A_Declaration
                 and then P_Rec.Decl_Kind = An_Enumeration_Literal_Specification
               then
                  EDef := First_Def_Name (Probe);
               elsif P_Rec.Elem_Kind = A_Defining_Name
                 and then P_Rec.Def_Name_Kind in
                   Asis.A_Defining_Enumeration_Literal | Asis.A_Defining_Character_Literal
               then
                  EDef := Probe;
               end if;
               if Node_Valid (EDef) then
                  declare
                     ET  : constant Node_Id   :=
                       (if Node_Valid (CR.Sem_Type) then CR.Sem_Type
                        else Resolve_Type_Mark (Get_Node (Callee_Decl).C3));
                     ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
                     PT  : constant String    :=
                       (if ETI.Kind = TK_Scalar and then Length (ETI.Pir_Type) > 0
                        then To_String (ETI.Pir_Type) else "i8");
                     Pos : constant Integer_64 := Lookup_Enum_Rep (Ctx, EDef);
                  begin
                     Res.Kind     := EK_Scalar;
                     Res.Ada_Type := ET;
                     Res.Pir_Type := To_Unbounded_String (PT);
                     Res.Align    := Natural'Max (1, ETI.Align);
                     Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Pos, PT, "el"));
                     return Res;
                  end;
               end if;
            end;
         end if;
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
         Info            : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Callee_Decl);
         Prot_T          : Node_Id;
         Is_Prot         : constant Boolean := Is_Protected_Op (Info.Decl_Node, Prot_T);
         In_Amb_Tag      : constant Unbounded_String := Ambient_Disp_Tag;
         Use_Amb_Tag     : Unbounded_String := Null_Unbounded_String;
         Is_Disp         : Boolean := CR.Is_Dispatching_Call;
         Ctrl_T          : Node_Id := Nil_Node_Id;
         Need_Dyn_Retbuf : Boolean := False;
         Formals         : Formal_Vecs.Vector;
         Prefix_Args_Buf : Unbounded_String;
         Has_Prefix_Args : Boolean := False;
         Formal_Args_Buf : Unbounded_String;
         Has_Formal_Args : Boolean := False;
         Args_Buf        : Unbounded_String;
         Copy_Outs       : Call_CopyOut_Vecs.Vector;
         Ctrl_Ptrs       : Str_Vecs.Vector;
         Ret_Buf         : Unbounded_String;
         Prot_Ptr        : Unbounded_String;
         Prot_Hdr        : Unbounded_String;
         Need_Lock       : constant Boolean := False;
         Ret_Pir         : Unbounded_String := To_Unbounded_String ("void");
         Call_R          : Unbounded_String;
         Dummy           : Unbounded_String;
         Profile_L2      : constant List_Slice :=
           (if Get_Node (Callee_Decl).Elem_Kind = A_Declaration
              and then (Get_Node (Callee_Decl).Decl_Kind in A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration
                        or else Get_Node (Callee_Decl).Is_Part_Of_Inherited)
              and then List_Length (Get_Node (Callee_Decl).L2) > 0
            then Get_Node (Callee_Decl).L2
            else Get_Node (Info.Decl_Node).L2);

         procedure Append_Prefix_Arg (S : String) is
         begin
            if Has_Prefix_Args then
               Append (Prefix_Args_Buf, ", ");
            end if;
            Has_Prefix_Args := True;
            Append (Prefix_Args_Buf, S);
         end Append_Prefix_Arg;

         procedure Build_Full_Args_Buf is
         begin
            Args_Buf := Prefix_Args_Buf;
            if Has_Formal_Args then
               if Has_Prefix_Args then
                  Append (Args_Buf, ", ");
               end if;
               Append (Args_Buf, Formal_Args_Buf);
            end if;
         end Build_Full_Args_Buf;
      begin
         Ambient_Disp_Tag := Null_Unbounded_String;

         if Info.Is_Function and then not Info.Ret_Composite and then Node_Valid (Info.Ret_Type) then
            declare
               RTI : constant Type_Info := Get_Type_Info (Ctx, Info.Ret_Type);
            begin
               Ret_Pir := (if RTI.Kind = TK_Task then To_Unbounded_String ("ptr") else RTI.Pir_Type);
            end;
         end if;

         -- Collect & bind formal/actual arguments (honoring renaming formal names & defaults!)
         Collect_Formals (Profile_L2, Formals);
         declare
            Is_Renaming  : constant Boolean :=
              Get_Node (Callee_Decl).Elem_Kind = A_Declaration
              and then Get_Node (Callee_Decl).Decl_Kind in
                A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration;
            Is_Inherited : constant Boolean :=
              Get_Node (Callee_Decl).Elem_Kind = A_Declaration
              and then Get_Node (Callee_Decl).Is_Part_Of_Inherited;
            Tgt_L2       : List_Slice := Get_Node (Info.Decl_Node).L2;
            Via_Wrapper  : Boolean := False;
         begin
            -- RM 8.5.4(7): A procedure/function renaming an entry, entry family member, or
            -- wrapped subprogram compiles via a wrapper (whose L2 equals Profile_L2), so unwind
            -- Sem_Extra / Sem_Decl / C2 to find the renamed entity's formal parameter constraints
            -- and ignore the renaming's own formal constraints!
            if Is_Renaming and then (Info.Decl_Node = Callee_Decl or else Tgt_L2 = Profile_L2) then
               declare
                  Cur_R : Node_Id := Callee_Decl;
                  Ren_E : Node_Id := Nil_Node_Id;
               begin
                  for Step in 1 .. 16 loop
                     exit when not Node_Valid (Cur_R);
                     declare
                        RR : constant Node_Rec := Get_Node (Cur_R);
                     begin
                        if RR.Elem_Kind = A_Declaration
                          and then RR.Decl_Kind in A_Procedure_Renaming_Declaration | A_Function_Renaming_Declaration
                        then
                           if Node_Valid (RR.Sem_Extra) and then RR.Sem_Extra /= Cur_R then
                              Cur_R := RR.Sem_Extra;
                           elsif Node_Valid (RR.Sem_Decl) and then RR.Sem_Decl /= Cur_R then
                              Cur_R := RR.Sem_Decl;
                           elsif Node_Valid (RR.C2) then
                              declare
                                 Expr : Node_Id := RR.C2;
                                 TD   : Node_Id := Nil_Node_Id;
                              begin
                                 if Get_Node (Expr).Elem_Kind = An_Expression
                                   and then Get_Node (Expr).Expr_Kind in An_Indexed_Component | A_Function_Call
                                   and then Node_Valid (Get_Node (Expr).C1)
                                 then
                                    Expr := Get_Node (Expr).C1;
                                 end if;
                                 if Get_Node (Expr).Elem_Kind = An_Expression
                                   and then Get_Node (Expr).Expr_Kind = A_Selected_Component
                                   and then Node_Valid (Get_Node (Expr).C2)
                                 then
                                    TD := Get_Node (Get_Node (Expr).C2).Sem_Decl;
                                    if not Node_Valid (TD) and then Node_Valid (Get_Node (Get_Node (Expr).C2).Sem_Def) then
                                       TD := Decl_Of_Def_Name (Get_Node (Get_Node (Expr).C2).Sem_Def);
                                    end if;
                                 end if;
                                 if not Node_Valid (TD) then
                                    TD := Get_Node (Expr).Sem_Decl;
                                    if not Node_Valid (TD) and then Node_Valid (Get_Node (Expr).Sem_Def) then
                                       TD := Decl_Of_Def_Name (Get_Node (Expr).Sem_Def);
                                    end if;
                                 end if;
                                 exit when not Node_Valid (TD) or else TD = Cur_R;
                                 Cur_R := TD;
                              end;
                           else
                              exit;
                           end if;
                        elsif RR.Elem_Kind = A_Declaration
                          and then RR.Decl_Kind in
                            An_Entry_Declaration
                            | A_Procedure_Declaration | A_Function_Declaration
                            | A_Procedure_Body_Declaration | A_Function_Body_Declaration
                        then
                           Ren_E := Cur_R;
                           exit;
                        else
                           exit;
                        end if;
                     end;
                  end loop;
                  if Node_Valid (Ren_E) and then List_Length (Get_Node (Ren_E).L2) > 0 then
                     Tgt_L2      := Get_Node (Ren_E).L2;
                     Via_Wrapper := True;
                  end if;
               end;
            end if;

            if Profile_L2 /= Tgt_L2 then
               -- Inherited / renamed call: preserve hidden __con_<p> arg expected by parent target subprogram,
               -- and for renamings / generic formal subprograms (RM 8.5.4(7)-(8), 12.6(10)) AND inherited
               -- subprograms (RM 3.4(27)), check/marshal against the target subprogram's formal subtypes!
               declare
                  Tgt_Formals : Formal_Vecs.Vector;
               begin
                  Collect_Formals (Tgt_L2, Tgt_Formals);
                  for K in 1 .. Natural'Min (Natural (Formals.Length), Natural (Tgt_Formals.Length)) loop
                     declare
                        TF      : constant Formal_Param := Tgt_Formals.Element (K);
                        FT      : constant Type_Info := Get_Type_Info (Ctx, TF.Param_Type);
                        FP      : Formal_Param := Formals.Element (K);
                        FPT     : constant Type_Info := Get_Type_Info (Ctx, FP.Param_Type);
                        Changed : Boolean := False;
                     begin
                        if Node_Valid (TF.Param_Type) then
                           if Via_Wrapper then
                              -- Entry-renaming wrapper ABI matches Callee_Decl's formals; only swap
                              -- subtype when representation/ABI matches (e.g. scalar/static-array subtypes).
                              if FT.Kind = FPT.Kind
                                and then (FT.Kind /= TK_Constrained_Array or else FT.Is_Dynamic = FPT.Is_Dynamic)
                              then
                                 FP.Param_Type := TF.Param_Type;
                                 Changed := True;
                              end if;
                           elsif Is_Renaming
                             or else (Is_Inherited
                                      and then (not FT.Is_Tagged
                                                or else Base_Type_Decl (FP.Param_Type) = Base_Type_Decl (TF.Param_Type)))
                           then
                              FP.Param_Type := TF.Param_Type;
                              Changed := True;
                           end if;
                        end if;
                        if not Via_Wrapper
                          and then not TF.Is_Access
                          and then TF.Mode in An_Out_Mode | An_In_Out_Mode
                          and then FT.Kind = TK_Record
                          and then Has_Defaulted_Discriminants (TF.Param_Type)
                        then
                           FP.Target_Mut_Disc := True;
                           Changed := True;
                        end if;
                        if Changed then
                           Formals.Replace_Element (K, FP);
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
         Bind_Actuals (Formals, Actuals);

         -- Determine controlling tagged type & dynamic/ambient dispatch mode (RM 3.9.2)
         Ctrl_T := Find_Subp_Controlling_Type
           (Ctx, Info.Decl_Node, Callee_Decl, Formals, Info.Is_Function, Info.Ret_Type);
         if not Is_Disp and then Node_Valid (Ctrl_T) then
            for K in 1 .. Natural (Formals.Length) loop
               declare
                  FP : constant Formal_Param := Formals.Element (K);
               begin
                  if Formal_Is_Controlling (FP, Ctrl_T)
                    and then Is_Expr_Dynamically_Tagged (Effective_Actual (FP), Ctrl_T)
                  then
                     Is_Disp := True;
                     exit;
                  end if;
               end;
            end loop;
         end if;
         if not Is_Disp
           and then Length (In_Amb_Tag) > 0
           and then Info.Is_Function
           and then Node_Valid (Ctrl_T)
           and then Node_Valid (Info.Ret_Type)
           and then Is_Tagged (Info.Ret_Type)
           and then not Is_Class_Wide (Info.Ret_Type)
           and then Full_Type_Decl (Base_Type_Decl (Info.Ret_Type)) = Ctrl_T
         then
            declare
               All_Indet : Boolean := True;
            begin
               for K in 1 .. Natural (Formals.Length) loop
                  declare
                     FP : constant Formal_Param := Formals.Element (K);
                  begin
                     if Formal_Is_Controlling (FP, Ctrl_T)
                       and then not Is_Tag_Indet_Expr (Ctx, Effective_Actual (FP), Ctrl_T)
                     then
                        All_Indet := False;
                        exit;
                     end if;
                  end;
               end loop;
               if All_Indet then
                  Use_Amb_Tag := In_Amb_Tag;
                  Is_Disp     := True;
               end if;
            end;
         end if;

         Need_Dyn_Retbuf :=
           Is_Disp
           and then Info.Is_Function
           and then Info.Ret_Composite
           and then not Info.Is_C_Import
           and then not Info.Ret_Uncon_Arr
           and then not Info.Ret_ClassWide
           and then Node_Valid (Info.Ret_Type)
           and then Node_Valid (Ctrl_T)
           and then Is_Tagged (Info.Ret_Type)
           and then not Is_Class_Wide (Info.Ret_Type)
           and then Full_Type_Decl (Base_Type_Decl (Info.Ret_Type)) = Ctrl_T;

         -- Protected object prefix & mutex acquisition
         if Is_Prot then
            if Node_Valid (Prefix_Node) and then Get_Node (Prefix_Node).Expr_Kind = A_Selected_Component then
               declare
                  Pfx_C1 : constant Node_Id := Get_Node (Prefix_Node).C1;
                  Pfx_T  : constant Node_Id := (if Node_Valid (Pfx_C1) then Get_Node (Pfx_C1).Sem_Type else Nil_Node_Id);
               begin
                  if Node_Valid (Pfx_T) and then Is_Access (Pfx_T) then
                     declare
                        PV : constant Expr_Val := Emit_Expr (Ctx, Pfx_C1);
                     begin
                        Emit_Null_Check (Ctx, To_String (PV.Reg));
                        Prot_Ptr := PV.Reg;
                     end;
                  else
                     Prot_Ptr := Emit_LValue (Ctx, Pfx_C1).Reg;
                  end if;
               end;
            elsif Length (Ctx.Cur_Prot_Reg) > 0 then
               Prot_Ptr := Ctx.Cur_Prot_Reg;
            end if;

            if Length (Prot_Ptr) > 0 then
               Append_Prefix_Arg (To_String (Prot_Ptr));
            end if;
         elsif Info.Needs_SL and then not Info.Is_C_Import then
            Append_Prefix_Arg (Compute_Static_Link (Ctx, Info.Parent_Subp));
         end if;

         -- Composite / unconstrained-array / class-wide return buffer
         -- (For dispatching controlling-result functions, allocate dynamically after Tag_R is loaded!)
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
            if Info.Is_Function
              and then Info.Ret_Composite
              and then (not Info.Is_C_Import or else Is_C_Retbuf)
              and then not Need_Dyn_Retbuf
            then
               Ret_Buf := To_Unbounded_String (Alloc_Return_Buffer (Ctx, Info.Ret_Type, Info.Ret_Uncon_Arr, Info.Ret_ClassWide));
               Append_Prefix_Arg (To_String (Ret_Buf));
            end if;
         end;

         Marshal_Arguments
           (Ctx, Formals, Info.Is_C_Import, Formal_Args_Buf, Has_Formal_Args, Copy_Outs, Ctrl_Ptrs,
            Callee_Body_Lvl => (if Is_Disp then 0 else Accessibility_Level (Info.Decl_Node) + 1),
            Ctrl_T          => Ctrl_T,
            Is_Disp_Call    => Is_Disp and then Length (Use_Amb_Tag) = 0,
            Inherit_Amb_Tag => To_String (Use_Amb_Tag));

         if Is_Disp and then (not Ctrl_Ptrs.Is_Empty or else Length (Use_Amb_Tag) > 0) then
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
                  Tag_R          : Unbounded_String;
                  VT_R           : Unbounded_String;
                  Slot_P         : constant String := Pir_Emit.Next_Reg (Ctx.E, "dvp");
                  Fn_Ptr         : constant String := Pir_Emit.Next_Reg (Ctx.E, "dfn");
                  Sig_Sym        : constant String := "@__ada_dsig_" & Pir_Emit.Img (Pir_Emit.Next_Sym_Id (Ctx.E));
                  Sig_Def        : constant String := Build_Param_Sig
                    (Ctx        => Ctx,
                     Decl_Node  => Info.Decl_Node,
                     Needs_SL   => Info.Needs_SL,
                     Ret_Comp   => Info.Ret_Composite,
                     Ret_Type   => Info.Ret_Type,
                     With_Names => False,
                     Is_C_ABI   => False);
                  DN_Disp        : constant Node_Id := First_Def_Name (Info.Decl_Node);
                  Is_Bool_Eq_Op  : constant Boolean :=
                    Info.Is_Function
                    and then Natural (Ctrl_Ptrs.Length) = 2
                    and then Length (Use_Amb_Tag) = 0
                    and then To_String (Ret_Pir) = "i8"
                    and then Ctx.Sem /= null
                    and then Node_Valid (Info.Ret_Type)
                    and then Is_Boolean_Type (Ctx.Sem.all, Info.Ret_Type)
                    and then Node_Valid (DN_Disp)
                    and then To_Lower (Name_Text (Get_Node (DN_Disp).Name)) = """=""";
               begin
                  Pir_Emit.Add_Sig_Decl (Ctx.E, Sig_Sym, "sig " & Sig_Sym & " = " & Sig_Def);
                  if Length (Use_Amb_Tag) > 0 then
                     Tag_R := Use_Amb_Tag;
                  else
                     declare
                        LR : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtag");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, LR & " = load.ptr " & To_String (Ctrl_Ptrs.Element (1)) & ", align 8");
                        Tag_R := To_Unbounded_String (LR);
                     end;
                  end if;

                  if Need_Dyn_Retbuf then
                     -- Allocate return buffer dynamically sized to the dispatched extension's tag size!
                     declare
                        Dyn_Sz : Unbounded_String;
                        Max_Sz : constant String := Pir_Emit.Next_Reg (Ctx.E, "drsz");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tag_size", To_String (Tag_R), "i64", Dyn_Sz, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, Max_Sz & " = max_s.i64 " & To_String (Dyn_Sz) & ", 8");
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Max_Sz & ", 8", "ptr", Ret_Buf);
                        Append_Prefix_Arg (To_String (Ret_Buf));
                     end;
                  end if;
                  Build_Full_Args_Buf;

                  if Is_Bool_Eq_Op then
                     -- RM 4.5.2(24) / RM 6.6(6) / RM 3.9.2(18): Dispatching "=" (and companion "/=")
                     -- returns False (True for "/=") when operand tags differ, without raising Constraint_Error!
                     declare
                        Eq_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "deqs");
                        Tag_2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtagc");
                        Eq_T    : constant String := Pir_Emit.Next_Reg (Ctx.E, "dteq");
                        Do_Eq   : constant String := Pir_Emit.Next_Label (Ctx.E, "deq_do");
                        Done_Eq : constant String := Pir_Emit.Next_Label (Ctx.E, "deq_dn");
                        Sub_R   : Unbounded_String;
                        Fin_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "deqr");
                     begin
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, Eq_Slot & " = alloca i8, align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i8 0, " & Eq_Slot & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, Tag_2 & " = load.ptr " & To_String (Ctrl_Ptrs.Element (2)) & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, Eq_T & " = cmp_eq.ptr " & To_String (Tag_R) & ", " & Tag_2);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Eq_T & ", " & Do_Eq & ", " & Done_Eq);
                        Pir_Emit.Emit_Label (Ctx.E, Do_Eq);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", To_String (Tag_R), "ptr", VT_R, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, Slot_P & " = elem_ptr ptr, " & To_String (VT_R) & ", " & Pir_Emit.Img (Slot));
                        Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & Slot_P & ", align 8");
                        Emit_Indirect_Call_Or_Invoke (Ctx, Sig_Sym, Fn_Ptr, To_String (Args_Buf), To_String (Ret_Pir), Sub_R);
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & To_String (Sub_R) & ", " & Eq_Slot & ", align 1");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_Eq);
                        Pir_Emit.Emit_Label (Ctx.E, Done_Eq);
                        Pir_Emit.Emit_Inst (Ctx.E, Fin_R & " = load.i8 " & Eq_Slot & ", align 1");
                        Call_R := To_Unbounded_String (Fin_R);
                     end;
                  else
                     -- RM 3.9.2(16): All controlling operands in a dispatching call must have the same tag!
                     if Ctx.Enable_Checks then
                        declare
                           Start_CI : constant Positive := (if Length (Use_Amb_Tag) > 0 then 1 else 2);
                        begin
                           for CI in Start_CI .. Natural (Ctrl_Ptrs.Length) loop
                              declare
                                 Tag_I : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtagc");
                                 Neq_T : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtne");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, Tag_I & " = load.ptr " & To_String (Ctrl_Ptrs.Element (CI)) & ", align 8");
                                 Pir_Emit.Emit_Inst (Ctx.E, Neq_T & " = cmp_ne.ptr " & To_String (Tag_R) & ", " & Tag_I);
                                 Emit_Check_Fail_If (Ctx, Neq_T, Constraint_Error_Tag (Ctx));
                              end;
                           end loop;
                        end;
                     end if;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", To_String (Tag_R), "ptr", VT_R, Nounwind => True);
                     Pir_Emit.Emit_Inst (Ctx.E, Slot_P & " = elem_ptr ptr, " & To_String (VT_R) & ", " & Pir_Emit.Img (Slot));
                     Pir_Emit.Emit_Inst (Ctx.E, Fn_Ptr & " = load.ptr " & Slot_P & ", align 8");
                     Emit_Indirect_Call_Or_Invoke (Ctx, Sig_Sym, Fn_Ptr, To_String (Args_Buf), To_String (Ret_Pir), Call_R);
                  end if;
               end;
            end;
         else
            -- Direct call (Ada or C-ABI)
            if Need_Dyn_Retbuf then
               Ret_Buf := To_Unbounded_String (Alloc_Return_Buffer (Ctx, Info.Ret_Type, Info.Ret_Uncon_Arr, Info.Ret_ClassWide));
               Append_Prefix_Arg (To_String (Ret_Buf));
            end if;
            Build_Full_Args_Buf;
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
         Ambient_Disp_Tag := In_Amb_Tag;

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
