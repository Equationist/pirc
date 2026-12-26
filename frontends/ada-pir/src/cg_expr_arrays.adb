-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Scalar;

package body Cg_Expr_Arrays is

   function Is_Named_No_Others_Agg (AN : TREE; Rem_D : Natural) return Boolean is
      Dim_Has_Named  : array (1 .. Max_Array_Dims) of Boolean := (others => False);
      Dim_Has_Others : array (1 .. Max_Array_Dims) of Boolean := (others => False);
      Max_D          : constant Natural := Min_Nat (Rem_D, Max_Array_Dims);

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
               if (KIND (IT) = DN_ASSOC or else KIND (IT) = DN_NAMED) then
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

   procedure Scan_Agg_Dim_Others
     (Agg_Node        : TREE;
      ND              : Natural;
      Dim_Has_Others  : out Bool_Array_4;
      All_Dims_Others : out Boolean)
   is
      L_Others : Bool_Array_4 := (others => False);
      All_O    : Boolean := True;
      Max_D    : constant Natural := Min_Nat (ND, Max_Array_Dims);

      procedure Scan (AN : TREE; Cur_D : Natural) is
         U : TREE := AN;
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
               if KIND (IT) = DN_ASSOC or else KIND (IT) = DN_NAMED then
                  declare
                     CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, IT));
                     Ch : TREE;
                  begin
                     while not IS_EMPTY (CS) loop
                        POP (CS, Ch);
                        if KIND (Ch) = DN_CHOICE_OTHERS then
                           L_Others (Cur_D) := True;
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
      Scan (Agg_Node, 1);
      for D_I in 1 .. Max_D loop
         if not L_Others (D_I) then
            All_O := False;
         end if;
      end loop;
      Dim_Has_Others  := L_Others;
      All_Dims_Others := All_O;
   end Scan_Agg_Dim_Others;

   procedure Try_Static_Agg_Size
     (Ctx           : Context;
      Agg_Node      : TREE;
      Tgt_TI        : Type_Info;
      ND            : Natural;
      Elem_Sz       : Natural;
      Is_Bit_Packed : Boolean;
      Others_Dims   : Bool_Array_4;
      Tot_Elems     : out Integer_64;
      Byte_Size     : out Natural;
      Is_Static     : out Boolean)
   is
      pragma Unreferenced (Ctx);
      Max_D    : constant Natural := Max_Nat (1, Min_Nat (ND, Max_Array_Dims));
      Cur_Agg  : TREE := Agg_Node;
      Prod     : Integer_64 := 1;
      Any_Null : Boolean := False;
   begin
      Tot_Elems := 0;
      Byte_Size := 0;
      Is_Static := False;
      for Dim_I in 1 .. Max_D loop
         declare
            Dim_Len : Integer_64 := 0;
         begin
            if Others_Dims (Dim_I) then
               if Tgt_TI.Kind /= TK_Constrained_Array or else Dim_I > Tgt_TI.NDims
                 or else not Tgt_TI.Dims (Dim_I).Is_Static
               then
                  return;
               end if;
               if Tgt_TI.Dims (Dim_I).Last < Tgt_TI.Dims (Dim_I).First then
                  Any_Null := True;
                  Dim_Len  := 0;
               else
                  declare
                     Diff : constant Unsigned_64 :=
                       U64_Mod (Tgt_TI.Dims (Dim_I).Last) - U64_Mod (Tgt_TI.Dims (Dim_I).First);
                  begin
                     if Diff >= To_U64 (Integer_64'Last) then
                        return;
                     end if;
                     Dim_Len := To_I64 (Diff) + 1;
                  end;
               end if;
               if not Is_Void_Tree (Cur_Agg) and then KIND (Cur_Agg) = DN_AGGREGATE then
                  declare
                     AL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Cur_Agg));
                     It : TREE;
                  begin
                     Cur_Agg := CONST_VOID;
                     if not IS_EMPTY (AL) then
                        POP (AL, It);
                        if KIND (It) = DN_ASSOC or else KIND (It) = DN_NAMED then
                           Cur_Agg := D (AS_EXP, It);
                        else
                           Cur_Agg := It;
                        end if;
                     end if;
                  end;
                  while not Is_Void_Tree (Cur_Agg)
                    and then (KIND (Cur_Agg) = DN_PARENTHESIZED or else KIND (Cur_Agg) = DN_QUALIFIED)
                  loop
                     Cur_Agg := D (AS_EXP, Cur_Agg);
                  end loop;
               else
                  Cur_Agg := CONST_VOID;
               end if;
            else
               if Is_Void_Tree (Cur_Agg) then
                  return;
               elsif KIND (Cur_Agg) = DN_STRING_LITERAL then
                  Dim_Len := Integer_64 (Decode_Ada_String_Lit (Sym_Name (Cur_Agg))'Length);
                  if Dim_Len = 0 then
                     Any_Null := True;
                  end if;
                  Cur_Agg := CONST_VOID;
               elsif KIND (Cur_Agg) = DN_AGGREGATE then
                  declare
                     Assocs : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Cur_Agg));
                     Item   : TREE;
                     Count  : Integer_64 := 0;
                     Got_R  : Boolean := False;
                     Has_NN : Boolean := False;
                     Min_Lo : Integer_64 := 0;
                     Max_Hi : Integer_64 := 0;
                     Next_A : TREE := CONST_VOID;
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
                                 if KIND (Ch) = DN_CHOICE_EXP then
                                    declare
                                       SV  : constant TREE := Safe_SM_Value (D (AS_EXP, Ch));
                                       Val : Integer_64;
                                       Ovf : Boolean;
                                    begin
                                       if not Has_Static_Val (SV) then
                                          return;
                                       end if;
                                       Eval_Int64_Checked (SV, Val, Ovf);
                                       if Ovf then
                                          return;
                                       end if;
                                       if not Has_NN then
                                          Min_Lo := Val;
                                          Max_Hi := Val;
                                          Has_NN := True;
                                       else
                                          if Val < Min_Lo then Min_Lo := Val; end if;
                                          if Val > Max_Hi then Max_Hi := Val; end if;
                                       end if;
                                       Got_R := True;
                                    end;
                                 elsif KIND (Ch) = DN_CHOICE_RANGE then
                                    declare
                                       DR : constant TREE := D (AS_DISCRETE_RANGE, Ch);
                                    begin
                                       if Is_Void_Tree (DR) or else KIND (DR) /= DN_RANGE then
                                          return;
                                       end if;
                                       declare
                                          V1 : constant TREE := Safe_SM_Value (D (AS_EXP1, DR));
                                          V2 : constant TREE := Safe_SM_Value (D (AS_EXP2, DR));
                                          Lo_V, Hi_V : Integer_64;
                                          O1, O2     : Boolean;
                                       begin
                                          if not Has_Static_Val (V1) or else not Has_Static_Val (V2) then
                                             return;
                                          end if;
                                          Eval_Int64_Checked (V1, Lo_V, O1);
                                          Eval_Int64_Checked (V2, Hi_V, O2);
                                          if O1 or else O2 then
                                             return;
                                          end if;
                                          if Lo_V <= Hi_V then
                                             if not Has_NN then
                                                Min_Lo := Lo_V;
                                                Max_Hi := Hi_V;
                                                Has_NN := True;
                                             else
                                                if Lo_V < Min_Lo then Min_Lo := Lo_V; end if;
                                                if Hi_V > Max_Hi then Max_Hi := Hi_V; end if;
                                             end if;
                                          end if;
                                          Got_R := True;
                                       end;
                                    end;
                                 else
                                    return;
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
                     if Got_R then
                        if not Has_NN then
                           Any_Null := True;
                           Dim_Len  := 0;
                        else
                           declare
                              Diff : constant Unsigned_64 := U64_Mod (Max_Hi) - U64_Mod (Min_Lo);
                           begin
                              if Diff >= To_U64 (Integer_64'Last) then
                                 return;
                              end if;
                              Dim_Len := To_I64 (Diff) + 1;
                           end;
                        end if;
                     else
                        Dim_Len := Count;
                        if Dim_Len = 0 then
                           Any_Null := True;
                        end if;
                     end if;
                     Cur_Agg := Next_A;
                     while not Is_Void_Tree (Cur_Agg)
                       and then (KIND (Cur_Agg) = DN_PARENTHESIZED or else KIND (Cur_Agg) = DN_QUALIFIED)
                     loop
                        Cur_Agg := D (AS_EXP, Cur_Agg);
                     end loop;
                  end;
               else
                  return;
               end if;
            end if;
            if not Any_Null then
               if Dim_Len <= 0 then
                  Any_Null := True;
               elsif Prod > Integer_64'Last / Dim_Len then
                  return;
               else
                  Prod := Prod * Dim_Len;
               end if;
            end if;
         end;
      end loop;
      if Any_Null then
         Tot_Elems := 0;
         Byte_Size := 0;
         Is_Static := True;
         return;
      end if;
      if Is_Bit_Packed then
         if Prod > Integer_64 (Natural'Last) * 8 - 7 then
            return;
         end if;
         Byte_Size := Natural ((Prod + 7) / 8);
      else
         declare
            ESz : constant Natural := Max_Nat (1, Elem_Sz);
         begin
            if Prod > Integer_64 (Natural'Last) / Integer_64 (ESz) then
               return;
            end if;
            Byte_Size := Natural (Prod) * ESz;
         end;
      end if;
      Tot_Elems := Prod;
      Is_Static := True;
   end Try_Static_Agg_Size;

   procedure Emit_Constrained_Array_Check
     (Ctx          : Context;
      Tgt_Type     : TREE;
      Tgt_TI       : Type_Info;
      Src_Val      : Expr_Val;
      Exact_Bounds : Boolean := False;
      Dst_Firsts   : Str_Array_4 := (others => Null_Unbounded_String);
      Dst_Lasts    : Str_Array_4 := (others => Null_Unbounded_String))
   is
      ND_A : constant Natural := Max_Nat (1, Min_Nat (Tgt_TI.NDims, Max_Array_Dims));
      Tgt  : Expr_Val;
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      Tgt.Kind     := EK_Slice;
      Tgt.Ada_Type := Tgt_Type;
      Tgt.NDims    := ND_A;
      for D_I in 1 .. ND_A loop
         if Length (Dst_Firsts (D_I)) > 0 then
            Tgt.First_Regs (D_I) := Dst_Firsts (D_I);
            Tgt.Last_Regs (D_I)  := Dst_Lasts (D_I);
         elsif D_I <= Tgt_TI.NDims and then not Is_Void_Tree (Tgt_TI.Dims (D_I).Idx_Type) then
            Emit_Index_Bounds (Ctx, Tgt_TI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
         end if;
      end loop;
      if Exact_Bounds then
         declare
            AV : constant Array_View := Resolve_Array_View (Ctx, Src_Val);
         begin
            Emit_Exact_Bounds_Check (Ctx, AV.Firsts, AV.Lasts, Tgt.First_Regs, Tgt.Last_Regs, ND_A);
         end;
      else
         Emit_Array_Length_Check (Ctx, Tgt, Src_Val, ND_A);
      end if;
   end Emit_Constrained_Array_Check;

   -- Super-null-safe and overflow-safe static constrained array total element count (from Start_Dim .. NDims)
   procedure Static_Array_Total_Elems
     (TI        : Type_Info;
      Total     : out Integer_64;
      Valid     : out Boolean;
      Start_Dim : Positive := 1)
   is
      ND    : constant Natural := Min_Nat (TI.NDims, Max_Array_Dims);
      L_Tot : Integer_64 := 1;
   begin
      Total := 0;
      Valid := False;
      if ND = 0 or else Start_Dim > ND then
         return;
      end if;
      for D_I in Start_Dim .. ND loop
         if not TI.Dims (D_I).Is_Static then
            return;
         end if;
      end loop;
      for D_I in Start_Dim .. ND loop
         if TI.Dims (D_I).Last < TI.Dims (D_I).First then
            Valid := True;
            return;
         end if;
      end loop;
      for D_I in Start_Dim .. ND loop
         declare
            F_U  : constant Unsigned_64 := U64_Mod (TI.Dims (D_I).First);
            L_U  : constant Unsigned_64 := U64_Mod (TI.Dims (D_I).Last);
            Diff : constant Unsigned_64 := L_U - F_U;
            Len  : Integer_64;
         begin
            if Diff >= To_U64 (Integer_64'Last) then
               return;
            end if;
            Len := To_I64 (Diff) + 1;
            if L_Tot > Integer_64'Last / Len then
               return;
            end if;
            L_Tot := L_Tot * Len;
         end;
      end loop;
      Total := L_Tot;
      Valid := True;
   end Static_Array_Total_Elems;

   function Emit_Bit_Load_At
     (Ctx     : Context;
      Val     : Expr_Val;
      Idx_I64 : String;
      Dst_Pir : String := "i8") return String
   is
      Bit_Idx : Unbounded_String := To_Unbounded_String (Idx_I64);
   begin
      if Length (Val.Bit_Idx_Reg) > 0 then
         declare
            Sum : constant String := Next_Reg (Ctx.E, "bla");
         begin
            Emit_Inst (Ctx.E, Sum & " = add.i64 " & To_String (Val.Bit_Idx_Reg) & ", " & Idx_I64);
            Bit_Idx := To_Unbounded_String (Sum);
         end;
      end if;
      return Emit_Bit_Load_Typed (Ctx, To_String (Val.Reg), To_String (Bit_Idx), Dst_Pir);
   end Emit_Bit_Load_At;

   procedure Get_Array_Dim_Bounds
     (Ctx       : Context;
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

   function Resolve_Array_View (Ctx : Context; V : Expr_Val) return Array_View is
      TI  : constant Type_Info := Get_Type_Info (Ctx, V.Ada_Type);
      ETI : constant Type_Info := Get_Type_Info (Ctx, TI.Elem_Type);
      ND  : Natural;
      Res : Array_View;
   begin
      if V.NDims > 0 then
         ND := Max_Nat (1, Min_Nat (V.NDims, Max_Array_Dims));
      else
         ND := Max_Nat (1, Min_Nat (TI.NDims, Max_Array_Dims));
      end if;
      Res.Data_Ptr   := V.Reg;
      Res.Ada_Type   := V.Ada_Type;
      Res.Elem_Type  := TI.Elem_Type;
      Res.Elem_Size  := Elem_Storage_Size (Ctx, ETI);
      Res.Elem_Align := Elem_Storage_Align (Ctx, ETI);
      Res.NDims      := ND;
      for D_I in 1 .. ND loop
         Get_Array_Dim_Bounds (Ctx, V, D_I, Res.Firsts (D_I), Res.Lasts (D_I));
      end loop;
      return Res;
   end Resolve_Array_View;

   procedure Emit_Discrete_Range
     (Ctx      : Context;
      Rng_Node : TREE;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String)
   is
      K    : constant NODE_NAME := KIND (Rng_Node);
      L_PT : Unbounded_String;
      L_Lo : Unbounded_String;
      L_Hi : Unbounded_String;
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
                        SV  : TREE;
                        Val : Integer_64;
                        Ovf : Boolean;
                     begin
                        if VN = 1 then
                           SV := V1;
                        else
                           SV := V2;
                        end if;
                        if Has_Static_Val (SV) then
                           Eval_Int64_Checked (SV, Val, Ovf);
                           if Ovf or else Val < BLo or else Val > BHi then
                              Emit_Always_Raise (Ctx, Prefix => "dro_u");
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
               L_PT := TI.Pir_Type;
               if Is_Fixed_Type (T) and then (P1 = "f32" or else P1 = "f64") then
                  L_Lo := To_Unbounded_String (Cg_Expr_Scalar.Emit_F64_To_Fixed_Ticks (Ctx, To_String (E1.Reg), P1, T, T_PT));
               elsif Is_Fixed_Type (T) or else T_PT = "f32" or else T_PT = "f64" then
                  L_Lo := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E1.Reg), P1, T_PT,
                               Is_Unsigned => Is_Unsigned_Scalar (E1.Ada_Type, P1)));
               else
                  -- P6-W4.5: Preserve widened signed endpoints (e.g. U8 range -1 .. 5) instead of truncating to i8!
                  if Int_Bits_Of_Pir (P1) > Int_Bits_Of_Pir (T_PT)
                    or else Int_Bits_Of_Pir (P2) > Int_Bits_Of_Pir (T_PT)
                    or else (Is_Unsigned_Scalar (T, T_PT)
                             and then (not Is_Unsigned_Scalar (E1.Ada_Type, P1)
                                       or else not Is_Unsigned_Scalar (E2.Ada_Type, P2)))
                  then
                     L_PT := To_Unbounded_String ("i64");
                  end if;
                  L_Lo := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E1.Reg), P1, To_String (L_PT),
                               Is_Unsigned => Is_Unsigned_Scalar (E1.Ada_Type, P1)));
               end if;
               if Is_Fixed_Type (T) and then (P2 = "f32" or else P2 = "f64") then
                  L_Hi := To_Unbounded_String (Cg_Expr_Scalar.Emit_F64_To_Fixed_Ticks (Ctx, To_String (E2.Reg), P2, T, To_String (L_PT)));
               else
                  L_Hi := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (E2.Reg), P2, To_String (L_PT),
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
               SR_Found : Boolean;
            begin
               L_PT := TI.Pir_Type;
               Try_Load_Saved_Range (Ctx, RTS, SR_PT, SR_Lo, SR_Hi, SR_Found);
               if SR_Found then
                  L_PT := SR_PT;
                  L_Lo := SR_Lo;
                  L_Hi := SR_Hi;
                  return;
               end if;
               Get_Discrete_Bounds_Ctx (Ctx, TS, St, Lo, Hi);
               if St then
                  declare
                     Is_U : constant Boolean := Is_Unsigned_Scalar (TS, To_String (L_PT));
                  begin
                     if not Cg_Expr_Scalar.Fits_In_Pir_Ty (Lo, To_String (L_PT), Is_U)
                       or else not Cg_Expr_Scalar.Fits_In_Pir_Ty (Hi, To_String (L_PT), Is_U)
                     then
                        L_PT := To_Unbounded_String ("i64");
                     end if;
                     L_Lo := To_Unbounded_String (Emit_Int_Const (Ctx, Lo, To_String (L_PT), "lo"));
                     L_Hi := To_Unbounded_String (Emit_Int_Const (Ctx, Hi, To_String (L_PT), "hi"));
                  end;
               else
                  Emit_Discrete_Range (Ctx, D (SM_RANGE, RTS), L_PT, L_Lo, L_Hi);
               end if;
            end Emit_Discrete_Subtype_Bounds;
         begin
            if KIND (SI) = DN_SUBTYPE_INDICATION then
               declare
                  C : constant TREE := D (AS_CONSTRAINT, SI);
               begin
                  if not Is_Void_Tree (C) and then (KIND (C) = DN_RANGE or else KIND (C) = DN_RANGE_ATTRIBUTE) then
                     Emit_Discrete_Range (Ctx, C, L_PT, L_Lo, L_Hi);
                     if Ctx.Enable_Checks then
                        declare
                           Def    : constant TREE := Get_Name_Defn (D (AS_NAME, SI));
                           Mark_T : TREE := CONST_VOID;
                        begin
                           if not Is_Void_Tree (Def) and then KIND (Def) in CLASS_TYPE_NAME then
                              Mark_T := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Def));
                           end if;
                           if not Is_Void_Tree (Mark_T) and then Is_Discrete_Type (Mark_T) then
                              declare
                                 NE    : constant String := Next_Reg (Ctx.E, "dsne");
                                 L_C   : constant String := Next_Label (Ctx.E, "dsc");
                                 L_O   : constant String := Next_Label (Ctx.E, "dso");
                                 Le_Op : constant String :=
                                   A83_Strings.Sel_Str (Is_Unsigned_Scalar (Mark_T, To_String (L_PT)), "cmp_le_u.", "cmp_le_s.");
                              begin
                                 Emit_Inst (Ctx.E, NE & " = " & Le_Op & To_String (L_PT) & " " & To_String (L_Lo) & ", " & To_String (L_Hi));
                                 Emit_Term (Ctx.E, "br " & NE & ", " & L_C & ", " & L_O);
                                 Emit_Label (Ctx.E, L_C);
                                 Emit_Range_Check (Ctx, To_String (L_Lo), To_String (L_PT), Mark_T);
                                 Emit_Range_Check (Ctx, To_String (L_Hi), To_String (L_PT), Mark_T);
                                 Emit_Term (Ctx.E, "jmp " & L_O);
                                 Emit_Label (Ctx.E, L_O);
                              end;
                           end if;
                        end;
                     end if;
                     Pir_Ty   := L_PT;
                     Low_Reg  := L_Lo;
                     High_Reg := L_Hi;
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
               Pfx_Def : TREE := CONST_VOID;
            begin
            if KIND (Pfx) = DN_USED_NAME_ID or else KIND (Pfx) = DN_SELECTED then
               Pfx_Def := Get_Name_Defn (Pfx);
            end if;
            if not Is_Void_Tree (Pfx_Def) and then KIND (Pfx_Def) in CLASS_TYPE_NAME then
               declare
                  TS  : constant TREE := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Pfx_Def));
                  TI  : constant Type_Info := Get_Type_Info (Ctx, TS);
                  CDim : constant Natural := Max_Nat (1, Min_Nat (Dim, Max_Nat (1, TI.NDims)));
                  IT  : constant TREE := TI.Dims (CDim).Idx_Type;
                  ITI : constant Type_Info := Get_Type_Info (Ctx, IT);
                  SR_PT, SR_Lo, SR_Hi : Unbounded_String;
                  SR_Found : Boolean;
               begin
                  L_PT := ITI.Pir_Type;
                  if TI.Dims (CDim).Is_Static then
                     declare
                        Is_U : constant Boolean := Is_Unsigned_Scalar (IT, To_String (L_PT));
                     begin
                        if not Cg_Expr_Scalar.Fits_In_Pir_Ty (TI.Dims (CDim).First, To_String (L_PT), Is_U)
                          or else not Cg_Expr_Scalar.Fits_In_Pir_Ty (TI.Dims (CDim).Last, To_String (L_PT), Is_U)
                        then
                           L_PT := To_Unbounded_String ("i64");
                        end if;
                        L_Lo := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (CDim).First, To_String (L_PT), "lo"));
                        L_Hi := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (CDim).Last, To_String (L_PT), "hi"));
                     end;
                  else
                     Try_Load_Saved_Range (Ctx, IT, SR_PT, SR_Lo, SR_Hi, SR_Found);
                     if SR_Found then
                        L_PT := SR_PT;
                        L_Lo := SR_Lo;
                        L_Hi := SR_Hi;
                     else
                        Emit_Discrete_Range (Ctx, D (SM_RANGE, Subst_Resolve_Type (Ctx, IT)), L_PT, L_Lo, L_Hi);
                     end if;
                  end if;
               end;
            else
               declare
                  Pfx_T : TREE := CONST_VOID;
                  Arr   : Expr_Val;
                  F32, L32 : Unbounded_String;
               begin
                  if KIND (Pfx) in CLASS_EXP then
                     Pfx_T := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx));
                  end if;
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
                     CDim : constant Natural := Max_Nat (1, Min_Nat (Dim, Max_Nat (1, TI.NDims)));
                     IT   : constant TREE := TI.Dims (CDim).Idx_Type;
                     ITI  : constant Type_Info := Get_Type_Info (Ctx, IT);
                  begin
                     Get_Array_Dim_Bounds (Ctx, Arr, CDim, F32, L32);
                     -- On <=32-bit targets, signed i32 (Integer/Positive/Natural) and signed i16
                     -- (on 16-bit targets) hold all valid Ada array bounds (including null ranges)
                     -- losslessly without widening loop IVs to i64! Keep signed i64 for unsigned
                     -- narrow index types (so 0..-1 on U8/U16 never wraps) and on 64-bit targets.
                     if Target_Ptr_Bytes (Ctx) <= 4
                       and then To_String (ITI.Pir_Type) = "i32"
                       and then not Is_Unsigned_Scalar (IT, "i32")
                     then
                        L_PT := To_Unbounded_String ("i32");
                        L_Lo := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F32), "i64", "i32"));
                        L_Hi := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L32), "i64", "i32"));
                     elsif Target_Ptr_Bytes (Ctx) <= 2
                       and then To_String (ITI.Pir_Type) = "i16"
                       and then not Is_Unsigned_Scalar (IT, "i16")
                     then
                        L_PT := To_Unbounded_String ("i16");
                        L_Lo := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F32), "i64", "i16"));
                        L_Hi := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L32), "i64", "i16"));
                     elsif Int_Bits_Of_Pir (To_String (ITI.Pir_Type)) < 64 then
                        L_PT := To_Unbounded_String ("i64");
                        L_Lo := F32;
                        L_Hi := L32;
                     else
                        L_PT := ITI.Pir_Type;
                        L_Lo := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F32), "i64", To_String (L_PT)));
                        L_Hi := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L32), "i64", To_String (L_PT)));
                     end if;
                  end;
               end;
            end if;
            end;
         end;
      else
         L_PT := To_Unbounded_String ("i32");
         L_Lo := To_Unbounded_String ("0");
         L_Hi := To_Unbounded_String ("0");
      end if;
      Pir_Ty   := L_PT;
      Low_Reg  := L_Lo;
      High_Reg := L_Hi;
   end Emit_Discrete_Range;

   procedure Emit_Index_Bounds
     (Ctx      : Context;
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
         SR_Found        : Boolean;
      begin
         Try_Load_Saved_Range (Ctx, IT, SR_PT, LR0, HR0, SR_Found);
         if SR_Found then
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
         Get_Discrete_Bounds_Ctx (Ctx, IT, St, Lo, Hi);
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
     (Ctx      : Context;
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

   function Emit_Dim_Len_Iptr
     (Ctx            : Context;
      First_64       : String;
      Last_64        : String;
      Bounds_Fit_I32 : Boolean := False) return String
   is
   begin
      if Target_Ptr_Bytes (Ctx) <= 4 and then Bounds_Fit_I32 then
         declare
            F32 : constant String := Next_Reg (Ctx.E, "dlpf");
            L32 : constant String := Next_Reg (Ctx.E, "dlpl");
            Ge  : constant String := Next_Reg (Ctx.E, "dlpg");
            D32 : constant String := Next_Reg (Ctx.E, "dlpd");
            N32 : constant String := Next_Reg (Ctx.E, "dlpn");
            R32 : constant String := Next_Reg (Ctx.E, "dlpr");
            RP  : constant String := Next_Reg (Ctx.E, "dlpp");
         begin
            Emit_Inst (Ctx.E, F32 & " = trunc.i32 " & First_64);
            Emit_Inst (Ctx.E, L32 & " = trunc.i32 " & Last_64);
            Emit_Inst (Ctx.E, Ge  & " = cmp_ge_s.i32 " & L32 & ", " & F32);
            Emit_Inst (Ctx.E, D32 & " = sub.i32 " & L32 & ", " & F32);
            Emit_Inst (Ctx.E, N32 & " = add.i32 " & D32 & ", 1");
            Emit_Inst (Ctx.E, R32 & " = select.i32 " & Ge & ", " & N32 & ", 0");
            Emit_Inst (Ctx.E, RP  & " = icvt_u.iptr " & R32);
            return RP;
         end;
      end if;
      declare
         L64 : constant String := Emit_Dim_Len_I64 (Ctx, First_64, Last_64);
         RP  : constant String := Next_Reg (Ctx.E, "dlpp");
      begin
         Emit_Inst (Ctx.E, RP & " = icvt_u.iptr " & L64);
         return RP;
      end;
   end Emit_Dim_Len_Iptr;

   function Emit_Dim_Len_Checked_I64
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String;
      Exc_Tag  : String := "";
      No_Ovf   : Boolean := False) return String
   is
      FV, LV : Integer_64 := 0;
      FO, LO : Boolean := False;
   begin
      Try_Parse_I64_Lit (First_64, FV, FO);
      Try_Parse_I64_Lit (Last_64, LV, LO);
      if FO and then LO then
         if LV < FV then
            return "0";
         elsif FV >= 0 or else LV <= Integer_64'Last + FV then
            declare
               Diff : constant Integer_64 := LV - FV;
            begin
               if Diff < Integer_64'Last then
                  return Img (Long_Integer (Diff + 1));
               end if;
            end;
         end if;
      end if;
      declare
         Ge  : constant String := Next_Reg (Ctx.E, "dlcg");
         D64 : constant String := Next_Reg (Ctx.E, "dlcd");
         N64 : constant String := Next_Reg (Ctx.E, "dlcn");
         Res : constant String := Next_Reg (Ctx.E, "dlcr");
      begin
         Emit_Inst (Ctx.E, Ge  & " = cmp_ge_s.i64 " & Last_64 & ", " & First_64);
         Emit_Inst (Ctx.E, D64 & " = sub.i64 " & Last_64 & ", " & First_64);
         if Ctx.Enable_Checks and then not No_Ovf then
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
      end;
   end Emit_Dim_Len_Checked_I64;

   function Emit_Range_End_Checked_I64
     (Ctx        : Context;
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
                     Emit_Inst (Ctx.E, Und & " = cmp_le_s.i64 " & Lo_64 & ", " & Img (Long_Integer (BT_Lo)));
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
               Emit_Inst (Ctx.E, En64 & ", " & Ovf & " = add_ovf_s.i64 " & Lo_64 & ", " & Img (Long_Integer (Count - 1)));
               Emit_Inst (Ctx.E, Oob & " = cmp_gt_s.i64 " & En64 & ", " & Hi_64);
               Emit_Inst (Ctx.E, Bad & " = or.i8 " & Ovf & ", " & Oob);
               Emit_Check_Fail_If (Ctx, Bad);
            end;
         else
            Emit_Inst (Ctx.E, En64 & " = add.i64 " & Lo_64 & ", " & Img (Long_Integer (Count - 1)));
         end if;
      end if;
      return En64;
   end Emit_Range_End_Checked_I64;

   procedure Emit_Agg_Pass1_Bounds
     (Ctx          : Context;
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
      Cur_Agg  : TREE := Agg_Node;
      L_Firsts : Str_Array_4;
      L_Lasts  : Str_Array_4;
   begin
      for Dim_I in 1 .. ND loop
         if Others_Dims (Dim_I) and then Tgt_TI.Kind = TK_Constrained_Array and then Dim_I <= Tgt_TI.NDims then
            Emit_Index_Bounds (Ctx, Tgt_TI.Dims (Dim_I).Idx_Type, L_Firsts (Dim_I), L_Lasts (Dim_I));
            -- Advance Cur_Agg to first inner subaggregate so inner dimensions still compute bounds!
            if not Is_Void_Tree (Cur_Agg) and then KIND (Cur_Agg) = DN_AGGREGATE then
               declare
                  AL : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Cur_Agg));
                  It : TREE;
               begin
                  Cur_Agg := CONST_VOID;
                  if not IS_EMPTY (AL) then
                     POP (AL, It);
                     if (KIND (It) = DN_ASSOC or else KIND (It) = DN_NAMED) then
                        Cur_Agg := D (AS_EXP, It);
                     else
                        Cur_Agg := It;
                     end if;
                  end if;
               end;
               while not Is_Void_Tree (Cur_Agg)
                 and then (KIND (Cur_Agg) = DN_PARENTHESIZED or else KIND (Cur_Agg) = DN_QUALIFIED)
               loop
                  Cur_Agg := D (AS_EXP, Cur_Agg);
               end loop;
            else
               Cur_Agg := CONST_VOID;
            end if;
         else
         declare
            Assocs  : SEQ_TYPE := MAKE;
            Item    : TREE;
            Count   : Integer_64 := 0;
            Got_R   : Boolean := False;
            Has_NN  : Unbounded_String;
            Next_A  : TREE := CONST_VOID;
            Base_IT : TREE := CONST_VOID;
         begin
            if not Is_Void_Tree (Cur_Agg) and then KIND (Cur_Agg) = DN_AGGREGATE then
               Assocs := LIST (D (AS_GENERAL_ASSOC_S, Cur_Agg));
            end if;
            if Dim_I <= Base_TI.NDims then
               Base_IT := Base_TI.Dims (Dim_I).Idx_Type;
            end if;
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
                              Save_Scalar_Slot (Ctx, To_String (L64), "i64", Target_Scalar_Align (Ctx, 8), SR.Lo_Ptr, SR.Is_Global);
                              Save_Scalar_Slot (Ctx, To_String (H64), "i64", Target_Scalar_Align (Ctx, 8), SR.Hi_Ptr, SR.Is_Global);
                              SR.Pir_Type   := To_Unbounded_String ("i64");
                              SR.Align      := Target_Scalar_Align (Ctx, 8);
                              SR.Owner_Subp := Ctx.Cur_Subp_Key;
                              Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, Tree_Key (Ch), SR);
                              U32_Vecs.Append (Rng_Keys, Tree_Key (Ch));
                              -- Check non-null choice range against BASE index subtype even if outer dim is null
                              if Ctx.Enable_Checks and then not Is_Void_Tree (Base_IT) then
                                 Emit_Non_Null_Index_Check (Ctx, To_String (L64), To_String (H64), Base_IT);
                              end if;
                              Emit_Inst (Ctx.E, Cur_NN & " = cmp_le_s.i64 " & To_String (L64) & ", " & To_String (H64));
                              if not Got_R then
                                 L_Firsts (Dim_I) := L64;
                                 L_Lasts (Dim_I)  := H64;
                                 Has_NN           := To_Unbounded_String (Cur_NN);
                                 Got_R            := True;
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
                                    Emit_Inst (Ctx.E, CL & " = cmp_lt_s.i64 " & To_String (L64) & ", " & To_String (L_Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, ML & " = select.i64 " & CL & ", " & To_String (L64) & ", " & To_String (L_Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, CH & " = cmp_gt_s.i64 " & To_String (H64) & ", " & To_String (L_Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, MH & " = select.i64 " & CH & ", " & To_String (H64) & ", " & To_String (L_Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, LF_Tmp & " = select.i64 " & Only_C & ", " & To_String (L64) & ", " & To_String (L_Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, LH_Tmp & " = select.i64 " & Only_C & ", " & To_String (H64) & ", " & To_String (L_Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, New_F  & " = select.i64 " & Both_NN & ", " & ML & ", " & LF_Tmp);
                                    Emit_Inst (Ctx.E, New_L  & " = select.i64 " & Both_NN & ", " & MH & ", " & LH_Tmp);
                                    Emit_Inst (Ctx.E, New_NN & " = or.i8 " & To_String (Has_NN) & ", " & Cur_NN);
                                    L_Firsts (Dim_I) := To_Unbounded_String (New_F);
                                    L_Lasts (Dim_I)  := To_Unbounded_String (New_L);
                                    Has_NN           := To_Unbounded_String (New_NN);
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
                                 Saved_Expr_Maps.Include (Ctx.Saved_Expr_Vals, Tree_Key (ChE), SE);
                                 U32_Vecs.Append (Exp_Keys, Tree_Key (ChE));
                              end if;
                              if Ctx.Enable_Checks and then not Is_Void_Tree (Base_IT) then
                                 Emit_Range_Check (Ctx, C64, "i64", Base_IT);
                              end if;
                              Emit_Inst (Ctx.E, One & " = const.i8 1");
                              if not Got_R then
                                 L_Firsts (Dim_I) := To_Unbounded_String (C64);
                                 L_Lasts (Dim_I)  := To_Unbounded_String (C64);
                                 Has_NN           := To_Unbounded_String (One);
                                 Got_R            := True;
                              else
                                 declare
                                    CL    : constant String := Next_Reg (Ctx.E, "amn");
                                    ML    : constant String := Next_Reg (Ctx.E, "alo");
                                    CH    : constant String := Next_Reg (Ctx.E, "amx");
                                    MH    : constant String := Next_Reg (Ctx.E, "ahi");
                                    New_F : constant String := Next_Reg (Ctx.E, "anf");
                                    New_L : constant String := Next_Reg (Ctx.E, "anl");
                                 begin
                                    Emit_Inst (Ctx.E, CL & " = cmp_lt_s.i64 " & C64 & ", " & To_String (L_Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, ML & " = select.i64 " & CL & ", " & C64 & ", " & To_String (L_Firsts (Dim_I)));
                                    Emit_Inst (Ctx.E, CH & " = cmp_gt_s.i64 " & C64 & ", " & To_String (L_Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, MH & " = select.i64 " & CH & ", " & C64 & ", " & To_String (L_Lasts (Dim_I)));
                                    Emit_Inst (Ctx.E, New_F & " = select.i64 " & To_String (Has_NN) & ", " & ML & ", " & C64);
                                    Emit_Inst (Ctx.E, New_L & " = select.i64 " & To_String (Has_NN) & ", " & MH & ", " & C64);
                                    L_Firsts (Dim_I) := To_Unbounded_String (New_F);
                                    L_Lasts (Dim_I)  := To_Unbounded_String (New_L);
                                    Has_NN           := To_Unbounded_String (One);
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
                  Idx_T : TREE := Base_IT;
                  En64  : Unbounded_String;
               begin
                  if Dim_I <= Tgt_TI.NDims then
                     Idx_T := Tgt_TI.Dims (Dim_I).Idx_Type;
                  end if;
                  Emit_Index_Bounds (Ctx, Idx_T, Idx_Lo_R, Idx_Hi_R);
                  En64 := To_Unbounded_String (Emit_Range_End_Checked_I64 (Ctx, To_String (Idx_Lo_R), Count, To_String (Idx_Hi_R), Idx_T));
                  L_Firsts (Dim_I) := Idx_Lo_R;
                  L_Lasts (Dim_I)  := En64;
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
               while not Is_Void_Tree (U) and then (KIND (U) = DN_PARENTHESIZED or else KIND (U) = DN_QUALIFIED) loop
                  U := D (AS_EXP, U);
               end loop;
               if Is_Void_Tree (U) or else KIND (U) /= DN_AGGREGATE then
                  return;
               end if;
               declare
                  AL     : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, U));
                  Item_S : TREE;
                  B_IT   : TREE := CONST_VOID;
               begin
                  if Cur_D <= Base_TI.NDims then
                     B_IT := Base_TI.Dims (Cur_D).Idx_Type;
                  end if;
                  while not IS_EMPTY (AL) loop
                     POP (AL, Item_S);
                     if (KIND (Item_S) = DN_ASSOC or else KIND (Item_S) = DN_NAMED) then
                        declare
                           CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, Item_S));
                           Ch : TREE;
                        begin
                           while not IS_EMPTY (CS) loop
                              POP (CS, Ch);
                              if KIND (Ch) = DN_CHOICE_RANGE
                                and then not Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Tree_Key (Ch))
                              then
                                 declare
                                    RT, RL, RH : Unbounded_String;
                                    L64, H64   : Unbounded_String;
                                    SR         : Saved_Range_Info;
                                 begin
                                    Emit_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), RT, RL, RH);
                                    L64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RL), To_String (RT), B_IT));
                                    H64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RH), To_String (RT), B_IT));
                                    Save_Scalar_Slot (Ctx, To_String (L64), "i64", Target_Scalar_Align (Ctx, 8), SR.Lo_Ptr, SR.Is_Global);
                                    Save_Scalar_Slot (Ctx, To_String (H64), "i64", Target_Scalar_Align (Ctx, 8), SR.Hi_Ptr, SR.Is_Global);
                                    SR.Pir_Type   := To_Unbounded_String ("i64");
                                    SR.Align      := Target_Scalar_Align (Ctx, 8);
                                    SR.Owner_Subp := Ctx.Cur_Subp_Key;
                                    Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, Tree_Key (Ch), SR);
                                    U32_Vecs.Append (Rng_Keys, Tree_Key (Ch));
                                 end;
                              elsif KIND (Ch) = DN_CHOICE_EXP then
                                 declare
                                    ChE : constant TREE := D (AS_EXP, Ch);
                                 begin
                                    if not Is_Void_Tree (ChE) and then not Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, Tree_Key (ChE)) then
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
                                             Saved_Expr_Maps.Include (Ctx.Saved_Expr_Vals, Tree_Key (ChE), SE);
                                             U32_Vecs.Append (Exp_Keys, Tree_Key (ChE));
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
      Firsts := L_Firsts;
      Lasts  := L_Lasts;
   end Emit_Agg_Pass1_Bounds;

   procedure Release_Agg_Pass1_Cache
     (Ctx      : Context;
      Rng_Keys : U32_Vecs.Vector;
      Exp_Keys : U32_Vecs.Vector)
   is
   begin
      for I in 0 .. U32_Vecs.Last_Index (Rng_Keys) loop
         Saved_Range_Maps.Exclude (Ctx.Saved_Type_Ranges, U32_Vecs.Element (Rng_Keys, I));
      end loop;
      for I in 0 .. U32_Vecs.Last_Index (Exp_Keys) loop
         Saved_Expr_Maps.Exclude (Ctx.Saved_Expr_Vals, U32_Vecs.Element (Exp_Keys, I));
      end loop;
   end Release_Agg_Pass1_Cache;

   procedure Emit_Array_Byte_Size_I64
     (Ctx           : Context;
      Firsts        : Str_Array_4;
      Lasts         : Str_Array_4;
      NDims         : Natural;
      Elem_Sz       : Natural;
      Tot_Elems     : out Unbounded_String;
      Tot_Bytes     : out Unbounded_String;
      Is_Bit_Packed : Boolean := False;
      Idx_Fits_I32  : Boolean := False)
   is
      ND    : constant Natural := Max_Nat (1, Min_Nat (NDims, Max_Array_Dims));
      ESz   : constant Natural := Max_Nat (1, Elem_Sz);
      Any_Z : Unbounded_String;
   begin
      if ND = 1 then
         declare
            Len1 : constant String := Emit_Dim_Len_Checked_I64
              (Ctx, To_String (Firsts (1)), To_String (Lasts (1)), Storage_Error_Tag (Ctx), No_Ovf => Idx_Fits_I32);
         begin
            Tot_Elems := To_Unbounded_String (Len1);
            if Is_Bit_Packed then
               Tot_Bytes := To_Unbounded_String (Emit_Packed_Byte_Size (Ctx, Len1));
            elsif ESz = 1 then
               Tot_Bytes := To_Unbounded_String (Len1);
            else
               declare
                  LV : Integer_64 := 0;
                  LO : Boolean := False;
               begin
                  Try_Parse_I64_Lit (Len1, LV, LO);
                  if LO and then LV >= 0 and then LV <= Integer_64'Last / Integer_64 (ESz) then
                     Tot_Bytes := To_Unbounded_String (Img (Long_Integer (LV * Integer_64 (ESz))));
                  elsif Idx_Fits_I32 and then ESz <= 1_000_000_000 then
                     declare
                        Byt : constant String := Next_Reg (Ctx.E, "asb");
                     begin
                        Emit_Inst (Ctx.E, Byt & " = mul.i64 " & Len1 & ", " & Img (ESz));
                        Tot_Bytes := To_Unbounded_String (Byt);
                     end;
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
            elsif ESz = 1 then
               Byt_R := Cur;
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
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1) return String
   is
   begin
      if Packed_Word_B = 1 or else Packed_Word_B = 2
        or else Packed_Word_B = 4 or else Packed_Word_B = 8
      then
         declare
            WT     : constant String :=
              Sel_Str (Packed_Word_B = 1, "i8",
                Sel_Str (Packed_Word_B = 2, "i16",
                  Sel_Str (Packed_Word_B = 4, "i32", "i64")));
            Eff_Al : constant Natural := Max_Nat (1, Min_Nat (Align, Target_Scalar_Align (Ctx, Packed_Word_B)));
            Sh_Idx : constant String := Emit_Int_Convert (Ctx, Bit_Idx_I64, "i64", WT);
            WV     : constant String := Next_Reg (Ctx.E, "bwv");
            Sh     : constant String := Next_Reg (Ctx.E, "bws");
            Res    : constant String := Next_Reg (Ctx.E, "bit");
         begin
            Emit_Inst (Ctx.E, WV & " = load." & WT & " " & Base_Ptr & ", align " & Img (Eff_Al));
            Emit_Inst (Ctx.E, Sh & " = shr." & WT & " " & WV & ", " & Sh_Idx);
            if WT = "i8" then
               Emit_Inst (Ctx.E, Res & " = and.i8 " & Sh & ", 1");
            else
               declare
                  T8 : constant String := Next_Reg (Ctx.E, "bwt");
               begin
                  Emit_Inst (Ctx.E, T8  & " = trunc.i8 " & Sh);
                  Emit_Inst (Ctx.E, Res & " = and.i8 " & T8 & ", 1");
               end;
            end if;
            return Res;
         end;
      end if;
      declare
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
         if Target_Ptr_Bytes (Ctx) <= 4 then
            declare
               BO_P : constant String := Next_Reg (Ctx.E, "bbop");
            begin
               Emit_Inst (Ctx.E, BO_P & " = icvt_u.iptr " & Byte_Off);
               Emit_Inst (Ctx.E, BP   & " = ptr_add.iptr " & Base_Ptr & ", " & BO_P);
            end;
         else
            Emit_Inst (Ctx.E, BP & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_Off);
         end if;
         Emit_Inst (Ctx.E, BV  & " = load.i8 " & BP & ", align 1");
         Emit_Inst (Ctx.E, Sh  & " = shr.i8 " & BV & ", " & Bit_S8);
         Emit_Inst (Ctx.E, Res & " = and.i8 " & Sh & ", 1");
         return Res;
      end;
   end Emit_Bit_Load;

   function Emit_Bit_Load_Typed
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Dst_Pir       : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1) return String
   is
      B8 : constant String := Emit_Bit_Load (Ctx, Base_Ptr, Bit_Idx_I64, Packed_Word_B, Align);
   begin
      if Dst_Pir = "i8" or else Dst_Pir = "" then
         return B8;
      end if;
      return Emit_Int_Convert (Ctx, B8, "i8", Dst_Pir, Is_Unsigned => True);
   end Emit_Bit_Load_Typed;

   procedure Emit_Bit_Store
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Val_I8        : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1)
   is
   begin
      if Packed_Word_B = 1 or else Packed_Word_B = 2
        or else Packed_Word_B = 4 or else Packed_Word_B = 8
      then
         declare
            WT     : constant String :=
              Sel_Str (Packed_Word_B = 1, "i8",
                Sel_Str (Packed_Word_B = 2, "i16",
                  Sel_Str (Packed_Word_B = 4, "i32", "i64")));
            Eff_Al : constant Natural := Max_Nat (1, Min_Nat (Align, Target_Scalar_Align (Ctx, Packed_Word_B)));
            Sh_Idx : constant String := Emit_Int_Convert (Ctx, Bit_Idx_I64, "i64", WT);
            Old_V  : constant String := Next_Reg (Ctx.E, "swov");
            Mask   : constant String := Next_Reg (Ctx.E, "swmk");
            NMask  : constant String := Next_Reg (Ctx.E, "swnm");
            Clrd   : constant String := Next_Reg (Ctx.E, "swcl");
            B1     : constant String := Next_Reg (Ctx.E, "swb1");
            BW_U   : Unbounded_String;
            Set_B  : constant String := Next_Reg (Ctx.E, "swsb");
            New_V  : constant String := Next_Reg (Ctx.E, "swnv");
         begin
            Emit_Inst (Ctx.E, Old_V & " = load." & WT & " " & Base_Ptr & ", align " & Img (Eff_Al));
            Emit_Inst (Ctx.E, Mask  & " = shl." & WT & " 1, " & Sh_Idx);
            Emit_Inst (Ctx.E, NMask & " = xor." & WT & " " & Mask & ", -1");
            Emit_Inst (Ctx.E, Clrd  & " = and." & WT & " " & Old_V & ", " & NMask);
            Emit_Inst (Ctx.E, B1    & " = and.i8 " & Val_I8 & ", 1");
            if WT = "i8" then
               BW_U := To_Unbounded_String (B1);
            else
               declare
                  Z : constant String := Next_Reg (Ctx.E, "swz");
               begin
                  Emit_Inst (Ctx.E, Z & " = zext." & WT & " " & B1);
                  BW_U := To_Unbounded_String (Z);
               end;
            end if;
            Emit_Inst (Ctx.E, Set_B & " = shl." & WT & " " & To_String (BW_U) & ", " & Sh_Idx);
            Emit_Inst (Ctx.E, New_V & " = or." & WT & " " & Clrd & ", " & Set_B);
            Emit_Inst (Ctx.E, "store." & WT & " " & New_V & ", " & Base_Ptr & ", align " & Img (Eff_Al));
            return;
         end;
      end if;
      declare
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
         if Target_Ptr_Bytes (Ctx) <= 4 then
            declare
               BO_P : constant String := Next_Reg (Ctx.E, "sbop");
            begin
               Emit_Inst (Ctx.E, BO_P & " = icvt_u.iptr " & Byte_Off);
               Emit_Inst (Ctx.E, BP   & " = ptr_add.iptr " & Base_Ptr & ", " & BO_P);
            end;
         else
            Emit_Inst (Ctx.E, BP & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_Off);
         end if;
         Emit_Inst (Ctx.E, Old_V    & " = load.i8 " & BP & ", align 1");
         Emit_Inst (Ctx.E, Mask     & " = shl.i8 1, " & Bit_S8);
         Emit_Inst (Ctx.E, NMask    & " = xor.i8 " & Mask & ", -1");
         Emit_Inst (Ctx.E, Clrd     & " = and.i8 " & Old_V & ", " & NMask);
         Emit_Inst (Ctx.E, B1       & " = and.i8 " & Val_I8 & ", 1");
         Emit_Inst (Ctx.E, Set_B    & " = shl.i8 " & B1 & ", " & Bit_S8);
         Emit_Inst (Ctx.E, New_V    & " = or.i8 " & Clrd & ", " & Set_B);
         Emit_Inst (Ctx.E, "store.i8 " & New_V & ", " & BP & ", align 1");
      end;
   end Emit_Bit_Store;

   procedure Emit_Bit_Store_Typed
     (Ctx           : Context;
      Base_Ptr      : String;
      Bit_Idx_I64   : String;
      Val_Reg       : String;
      Val_Pir       : String;
      Packed_Word_B : Natural := 0;
      Align         : Natural := 1)
   is
   begin
      if Val_Pir = "i8" or else Val_Pir = "" then
         Emit_Bit_Store (Ctx, Base_Ptr, Bit_Idx_I64, Val_Reg, Packed_Word_B, Align);
      else
         Emit_Bit_Store (Ctx, Base_Ptr, Bit_Idx_I64, Emit_Int_Convert (Ctx, Val_Reg, Val_Pir, "i8"), Packed_Word_B, Align);
      end if;
   end Emit_Bit_Store_Typed;

   function Emit_Packed_Byte_Size
     (Ctx            : Context;
      Total_Bits_I64 : String) return String
   is
      Pos : constant String := Next_Reg (Ctx.E, "pbp");
      P7  : constant String := Next_Reg (Ctx.E, "pb7");
      Sh  : constant String := Next_Reg (Ctx.E, "pbs");
      Res : constant String := Next_Reg (Ctx.E, "pbr");
   begin
      -- Branchless (Total_Bits > 0 ? (Total_Bits + 7) >> 3 : 0), safe even if Total_Bits = 0
      Emit_Inst (Ctx.E, Pos & " = cmp_gt_s.i64 " & Total_Bits_I64 & ", 0");
      Emit_Inst (Ctx.E, P7  & " = add.i64 " & Total_Bits_I64 & ", 7");
      Emit_Inst (Ctx.E, Sh  & " = shr.i64 " & P7 & ", 3");
      Emit_Inst (Ctx.E, Res & " = select.i64 " & Pos & ", " & Sh & ", 0");
      return Res;
   end Emit_Packed_Byte_Size;

   procedure Emit_Packed_Tail_Mask
     (Ctx            : Context;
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
         Emit_Inst (Ctx.E, Msk      & " = sub.i8 " & Sh1 & ", 1");
         Emit_Inst (Ctx.E, Cln      & " = and.i8 " & Old_B & ", " & Msk);
         Emit_Inst (Ctx.E, "store.i8 " & Cln & ", " & LP & ", align 1");
         Emit_Term (Ctx.E, "jmp " & L_End);
      end;
      Emit_Label (Ctx.E, L_End);
   end Emit_Packed_Tail_Mask;

   procedure Emit_Packed_Bit_Copy
     (Ctx         : Context;
      Dst_Ptr     : String;
      Dst_Bit_Off : String;
      Src_Ptr     : String;
      Src_Bit_Off : String;
      Count_I64   : String;
      May_Alias   : Boolean := True)
   is
      Use_Dst_Off : constant String := A83_Strings.Sel_Str (Dst_Bit_Off'Length > 0, Dst_Bit_Off, "0");
      Use_Src_Off : constant String := A83_Strings.Sel_Str (Src_Bit_Off'Length > 0, Src_Bit_Off, "0");
   begin
      if Use_Dst_Off = "0" and then Use_Src_Off = "0" then
         -- Copy whole bytes via memmove and read-modify-write any partial trailing byte
         -- so sibling bitfields sharing the trailing byte are never clobbered (LRM 5.2, 13.4).
         declare
            Whole : constant String := Next_Reg (Ctx.E, "pbcw");
            Rem_B : constant String := Next_Reg (Ctx.E, "pbcr");
            Has_R : constant String := Next_Reg (Ctx.E, "pbch");
            L_Rem : constant String := Next_Label (Ctx.E, "pbtr");
            L_End : constant String := Next_Label (Ctx.E, "pbte");
         begin
            Emit_Inst (Ctx.E, Whole & " = shr.i64 " & Count_I64 & ", 3");
            Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_Ptr & ", " & Whole & ", align 1");
            Emit_Inst (Ctx.E, Rem_B & " = and.i64 " & Count_I64 & ", 7");
            Emit_Inst (Ctx.E, Has_R & " = cmp_ne.i64 " & Rem_B & ", 0");
            Emit_Term (Ctx.E, "br " & Has_R & ", " & L_Rem & ", " & L_End);
            Emit_Label (Ctx.E, L_Rem);
            declare
               DP    : constant String := Next_Reg (Ctx.E, "pbdp");
               SP    : constant String := Next_Reg (Ctx.E, "pbsp");
               Old_D : constant String := Next_Reg (Ctx.E, "pbod");
               Src_B : constant String := Next_Reg (Ctx.E, "pbsb");
               R8    : constant String := Next_Reg (Ctx.E, "pbr8");
               Sh1   : constant String := Next_Reg (Ctx.E, "pbs1");
               Msk   : constant String := Next_Reg (Ctx.E, "pbmk");
               NMsk  : constant String := Next_Reg (Ctx.E, "pbnm");
               Keep  : constant String := Next_Reg (Ctx.E, "pbkp");
               Take  : constant String := Next_Reg (Ctx.E, "pbtk");
               New_B : constant String := Next_Reg (Ctx.E, "pbnb");
            begin
               Emit_Inst (Ctx.E, DP    & " = ptr_add.i64 " & Dst_Ptr & ", " & Whole);
               Emit_Inst (Ctx.E, SP    & " = ptr_add.i64 " & Src_Ptr & ", " & Whole);
               Emit_Inst (Ctx.E, Old_D & " = load.i8 " & DP & ", align 1");
               Emit_Inst (Ctx.E, Src_B & " = load.i8 " & SP & ", align 1");
               Emit_Inst (Ctx.E, R8    & " = trunc.i8 " & Rem_B);
               Emit_Inst (Ctx.E, Sh1   & " = shl.i8 1, " & R8);
               Emit_Inst (Ctx.E, Msk   & " = sub.i8 " & Sh1 & ", 1");
               Emit_Inst (Ctx.E, NMsk  & " = xor.i8 " & Msk & ", -1");
               Emit_Inst (Ctx.E, Keep  & " = and.i8 " & Old_D & ", " & NMsk);
               Emit_Inst (Ctx.E, Take  & " = and.i8 " & Src_B & ", " & Msk);
               Emit_Inst (Ctx.E, New_B & " = or.i8 " & Keep & ", " & Take);
               Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & DP & ", align 1");
               Emit_Term (Ctx.E, "jmp " & L_End);
            end;
            Emit_Label (Ctx.E, L_End);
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
            procedure On_Bit (C : Context; IR : String) is
               SI : Unbounded_String;
               DI : Unbounded_String;
               BV : Unbounded_String;
            begin
               if To_String (Read_Off) = "0" then
                  SI := To_Unbounded_String (IR);
               else
                  declare
                     R_S : constant String := Next_Reg (C.E, "pbcs");
                  begin
                     Emit_Inst (C.E, R_S & " = add.i64 " & To_String (Read_Off) & ", " & IR);
                     SI := To_Unbounded_String (R_S);
                  end;
               end if;
               if Use_Dst_Off = "0" then
                  DI := To_Unbounded_String (IR);
               else
                  declare
                     R_D : constant String := Next_Reg (C.E, "pbcd");
                  begin
                     Emit_Inst (C.E, R_D & " = add.i64 " & Use_Dst_Off & ", " & IR);
                     DI := To_Unbounded_String (R_D);
                  end;
               end if;
               BV := To_Unbounded_String (Emit_Bit_Load (C, To_String (Read_Ptr), To_String (SI)));
               Emit_Bit_Store (C, Dst_Ptr, To_String (DI), To_String (BV));
            end On_Bit;
            procedure Run_Loop is new Emit_Counted_I64_Loop (On_Iter => On_Bit);
         begin
            Run_Loop (Ctx, Count_I64, "pbc");
         end;
      end;
   end Emit_Packed_Bit_Copy;

   function Emit_Materialize_Bit_Slice
     (Ctx : Context;
      Src : Expr_Val) return Expr_Val
   is
      Res : Expr_Val := Src;
   begin
      if not Src.Is_Bit_Packed or else Length (Src.Bit_Idx_Reg) = 0 then
         return Src;
      end if;
      declare
         ND    : constant Natural := Max_Nat (1, Min_Nat (Max_Nat (Src.NDims, 1), Max_Array_Dims));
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
     (Ctx   : Context;
      LHS   : Expr_Val;
      RHS   : Expr_Val;
      NDims : Natural)
   is
      ND : constant Natural := Max_Nat (1, Min_Nat (NDims, Max_Array_Dims));
      Any_Mis : Unbounded_String;
      L_Null  : Unbounded_String;
      R_Null  : Unbounded_String;

      function Dim1_Idx_Fits_I32 (T : TREE) return Boolean is
         RT : constant TREE := Subst_Resolve_Type (Ctx, T);
         TI : Type_Info;
      begin
         if Is_Void_Tree (RT) then
            return False;
         end if;
         TI := Get_Type_Info (Ctx, RT);
         if (TI.Kind = TK_Constrained_Array or else TI.Kind = TK_Unconstrained_Array)
           and then TI.NDims >= 1 and then not Is_Void_Tree (TI.Dims (1).Idx_Type)
         then
            declare
               BT : constant TREE := Subst_Base_Type (Ctx, TI.Dims (1).Idx_Type);
            begin
               return not Is_Void_Tree (BT) and then Is_Discrete_Type (BT) and then Scalar_Bits (BT) <= 32;
            end;
         end if;
         return False;
      end Dim1_Idx_Fits_I32;
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      -- Fast path for 1-D arrays with <=32-bit index base types (e.g. String):
      -- compute exact overflow-free i64 lengths so backend GVN/CSE merges with 'Length / byte-size!
      if ND = 1 and then Dim1_Idx_Fits_I32 (LHS.Ada_Type) and then Dim1_Idx_Fits_I32 (RHS.Ada_Type) then
         declare
            LF, LL, RF, RL : Unbounded_String;
            LLen, RLen     : Unbounded_String;
            Mis            : constant String := Next_Reg (Ctx.E, "almis");
         begin
            Get_Array_Dim_Bounds (Ctx, LHS, 1, LF, LL);
            Get_Array_Dim_Bounds (Ctx, RHS, 1, RF, RL);
            LLen := To_Unbounded_String (Emit_Dim_Len_Checked_I64 (Ctx, To_String (LF), To_String (LL), No_Ovf => True));
            RLen := To_Unbounded_String (Emit_Dim_Len_Checked_I64 (Ctx, To_String (RF), To_String (RL), No_Ovf => True));
            Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & To_String (LLen) & ", " & To_String (RLen));
            Emit_Check_Fail_If (Ctx, Mis);
            return;
         end;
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
     (Ctx      : Context;
      Desc_Ptr : String;
      Data_Ptr : String;
      Firsts   : Str_Array_4;
      Lasts    : Str_Array_4;
      ND       : Natural;
      Desc_Ty  : String := "@__ada_arr_desc";
      Align    : Natural := 8;
      Bit_Off  : String := "")
   is
      P0     : constant String := Next_Reg (Ctx.E, "adp0");
      Al_P   : constant String := Img (Max_Nat (1, Min_Nat (Target_Ptr_Align (Ctx), Align)));
      Al_I64 : constant String := Img (Max_Nat (1, Min_Nat (Target_Scalar_Align (Ctx, 8), Align)));
   begin
      Emit_Inst (Ctx.E, P0 & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", 0");
      Emit_Inst (Ctx.E, "store.ptr " & Data_Ptr & ", " & P0 & ", align " & Al_P);
      for D_Idx in 1 .. Min_Nat (ND, Max_Array_Dims) loop
         declare
            FP : constant String := Next_Reg (Ctx.E, "adfp");
            LP : constant String := Next_Reg (Ctx.E, "adlp");
         begin
            Emit_Inst (Ctx.E, FP & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", " & Img (2 * D_Idx - 1));
            Emit_Inst (Ctx.E, "store.i64 " & To_String (Firsts (D_Idx)) & ", " & FP & ", align " & Al_I64);
            Emit_Inst (Ctx.E, LP & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", " & Img (2 * D_Idx));
            Emit_Inst (Ctx.E, "store.i64 " & To_String (Lasts (D_Idx)) & ", " & LP & ", align " & Al_I64);
         end;
      end loop;
      if Desc_Ty = "@__ada_arr_desc" then
         declare
            BP  : constant String := Next_Reg (Ctx.E, "adbp");
            B_V : constant String := A83_Strings.Sel_Str (Bit_Off'Length > 0, Bit_Off, "0");
         begin
            Emit_Inst (Ctx.E, BP & " = field_ptr @__ada_arr_desc, " & Desc_Ptr & ", " & Img (2 * Max_Array_Dims + 1));
            Emit_Inst (Ctx.E, "store.i64 " & B_V & ", " & BP & ", align " & Al_I64);
         end;
      end if;
   end Emit_Store_Arr_Desc;

   procedure Emit_Unpack_Arr_Desc
     (Ctx          : Context;
      Desc_Ptr     : String;
      Des_T        : TREE;
      Out_Val      : out Expr_Val;
      Desc_Ty      : String := "@__ada_arr_desc";
      Align        : Natural := 8;
      Load_Bit_Off : Boolean := False)
   is
      DTI    : constant Type_Info := Get_Type_Info (Ctx, Des_T);
      ETI    : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
      ND     : constant Natural := Max_Nat (1, Min_Nat (DTI.NDims, Max_Array_Dims));
      P0     : constant String := Next_Reg (Ctx.E, "adp");
      D0     : constant String := Next_Reg (Ctx.E, "add");
      Al_P   : constant String := Img (Max_Nat (1, Min_Nat (Target_Ptr_Align (Ctx), Align)));
      Al_I64 : constant String := Img (Max_Nat (1, Min_Nat (Target_Scalar_Align (Ctx, 8), Align)));
   begin
      Emit_Inst (Ctx.E, P0 & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", 0");
      Emit_Inst (Ctx.E, D0 & " = load.ptr " & P0 & ", align " & Al_P);
      Out_Val.Kind          := EK_Slice;
      Out_Val.Reg           := To_Unbounded_String (D0);
      Out_Val.Pir_Type      := To_Unbounded_String ("ptr");
      Out_Val.Ada_Type      := Des_T;
      if DTI.Is_Bit_Packed then
         Out_Val.Align := 1;
      else
         Out_Val.Align := ETI.Align;
      end if;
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
            Emit_Inst (Ctx.E, FV & " = load.i64 " & FP & ", align " & Al_I64);
            Emit_Inst (Ctx.E, LP & " = field_ptr " & Desc_Ty & ", " & Desc_Ptr & ", " & Img (2 * D_Idx));
            Emit_Inst (Ctx.E, LV & " = load.i64 " & LP & ", align " & Al_I64);
            Out_Val.First_Regs (D_Idx) := To_Unbounded_String (FV);
            Out_Val.Last_Regs (D_Idx)  := To_Unbounded_String (LV);
         end;
      end loop;
      if Load_Bit_Off and then DTI.Is_Bit_Packed and then Desc_Ty = "@__ada_arr_desc" then
         declare
            BP : constant String := Next_Reg (Ctx.E, "adbp");
            BV : constant String := Next_Reg (Ctx.E, "adbo");
         begin
            Emit_Inst (Ctx.E, BP & " = field_ptr @__ada_arr_desc, " & Desc_Ptr & ", " & Img (2 * Max_Array_Dims + 1));
            Emit_Inst (Ctx.E, BV & " = load.i64 " & BP & ", align " & Al_I64);
            Out_Val.Bit_Idx_Reg := To_Unbounded_String (BV);
         end;
      end if;
   end Emit_Unpack_Arr_Desc;

   function Is_Slice_Renaming_Expr
     (Ctx   : Context;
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
                  return (CTI.Kind = TK_Constrained_Array or else CTI.Kind = TK_Unconstrained_Array);
               end;
            when DN_ALL =>
               declare
                  Pfx_E : constant TREE := D (AS_NAME, Cur);
                  Pfx_T : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (Pfx_E) and then KIND (Pfx_E) in CLASS_EXP then
                     Pfx_T := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E));
                  end if;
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
                  elsif (KIND (Def) = DN_COMPONENT_ID or else KIND (Def) = DN_DISCRIMINANT_ID) then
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
                  if (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID)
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

   function Is_Bit_Elem_Renaming_Expr
     (Ctx   : Context;
      Ren_E : TREE;
      ATy   : TREE) return Boolean
   is
      TI  : constant Type_Info := Get_Type_Info (Ctx, ATy);
      Cur : TREE := Ren_E;
   begin
      if TI.Kind /= TK_Scalar then
         return False;
      end if;
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         case KIND (Cur) is
            when DN_PARENTHESIZED =>
               Cur := D (AS_EXP, Cur);
            when DN_INDEXED =>
               declare
                  Pfx_E : constant TREE := D (AS_NAME, Cur);
                  Pfx_T : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (Pfx_E) and then KIND (Pfx_E) in CLASS_EXP then
                     Pfx_T := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Pfx_E));
                     if not Is_Void_Tree (Pfx_T) and then Is_Access_Type (Pfx_T) then
                        Pfx_T := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Pfx_T));
                     end if;
                  end if;
                  return not Is_Void_Tree (Pfx_T) and then Get_Type_Info (Ctx, Pfx_T).Is_Bit_Packed;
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
                  if Is_Void_Tree (Def) or else KIND (Def) = DN_COMPONENT_ID or else KIND (Def) = DN_DISCRIMINANT_ID then
                     return False;
                  end if;
                  Cur := Des;
               end;
            when DN_USED_OBJECT_ID | DN_USED_NAME_ID =>
               declare
                  Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Cur)));
               begin
                  if not Is_Void_Tree (Def)
                    and then (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID)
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
   end Is_Bit_Elem_Renaming_Expr;

end Cg_Expr_Arrays;
