-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Array expressions, slices, indexing, concatenation, aggregates,
-- length/bounds checks, and sliding copies.

with Asis;
with Asis.Store; use Asis.Store;
with A95_Sem; use A95_Sem;
with A95_Sem.Types; use A95_Sem.Types;
with A95_Univ;
with A95_CG_Expr.Composite;
with Pir_Emit; use Pir_Emit;

with A95_Containers;

package body A95_CG_Expr.Arrays is

   use Asis;
   subtype Context is A95_CG_State.Context;
   use type A95_Univ.Static_Val_Kind;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Decode_Ada_String_Lit (Raw : String) return String is
      Res : Unbounded_String;
      I   : Positive;
      Lo  : Positive := Raw'First;
      Hi  : Natural  := Raw'Last;
   begin
      if Raw'Length >= 2 and then Raw (Raw'First) = '"' and then Raw (Raw'Last) = '"' then
         Lo := Raw'First + 1;
         Hi := Raw'Last - 1;
      end if;
      I := Lo;
      while I <= Hi loop
         if Raw (I) = '"' and then I + 1 <= Hi and then Raw (I + 1) = '"' then
            Append (Res, '"');
            I := I + 2;
         else
            Append (Res, Raw (I));
            I := I + 1;
         end if;
      end loop;
      return To_String (Res);
   end Decode_Ada_String_Lit;

   function Lookup_Char_Enum_Pos
     (Ctx    : Context;
      Elem_T : Node_Id;
      Ch     : Character) return Integer_64
   is
      Root_T : constant Node_Id := Root_Type_Decl (Base_Type_Decl (Elem_T));
   begin
      if not Node_Valid (Root_T) then
         return Integer_64 (Character'Pos (Ch));
      end if;
      if Root_T = Ctx.Sem.Std.Character_Decl or else Root_T = Ctx.Sem.Std.Wide_Char_Decl then
         if Ctx.Sem /= null then
            declare
               Rep_V : Integer_64 := 0;
               Found : Boolean := False;
            begin
               Has_Enum_Rep_Val (Ctx.Sem, Elem_T, Character'Pos (Ch), Rep_V, Found);
               if Found then
                  return Rep_V;
               end if;
            end;
         end if;
         return Integer_64 (Character'Pos (Ch));
      end if;
      declare
         Decl_R : constant Node_Rec := Get_Node (Root_T);
         TDef   : constant Node_Id  := Decl_R.C2;
      begin
         if Node_Valid (TDef)
           and then Get_Node (TDef).Def_Kind = A_Type_Definition
           and then Get_Node (TDef).Type_Kind = An_Enumeration_Type_Definition
         then
            declare
               Lits   : constant List_Slice := Get_Node (TDef).L1;
               Target : constant String     := "'" & Ch & "'";
            begin
               for K in 1 .. List_Length (Lits) loop
                  declare
                     Lit_Decl : constant Node_Id := List_Item (Lits, K);
                     Def_N    : constant Node_Id := First_Def_Name (Lit_Decl);
                     N_Id     : Node_Id := Lit_Decl;
                  begin
                     if Node_Valid (Def_N) then
                        N_Id := Def_N;
                     end if;
                     declare
                        Lit_Txt : constant String := Name_Text (Get_Node (N_Id).Name);
                     begin
                        if Lit_Txt = Target then
                           if Ctx.Sem /= null then
                              declare
                                 Rep_V : Integer_64 := 0;
                                 Found : Boolean := False;
                              begin
                                 Has_Enum_Rep_Val (Ctx.Sem, Elem_T, K - 1, Rep_V, Found);
                                 if Found then
                                    return Rep_V;
                                 end if;
                              end;
                           end if;
                           if Has_Sem (N_Id) then
                              declare
                                 SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, N_Id);
                              begin
                                 if SI.Has_Enum_Rep then
                                    return SI.Enum_Rep_Val;
                                 end if;
                              end;
                           end if;
                           return Integer_64 (K - 1);
                        end if;
                     end;
                  end;
               end loop;
            end;
         end if;
      end;
      return Integer_64 (Character'Pos (Ch));
   end Lookup_Char_Enum_Pos;

   function Emit_Arr_Elem_Ptr
     (Ctx      : Context;
      Arr_TI   : Type_Info;
      Elem_TI  : Type_Info;
      Base_Ptr : String;
      Idx_64   : String) return String
   is
   begin
      if Arr_TI.Comp_Stride > 0 then
         declare
            Off : constant String := Next_Reg (Ctx.E, "csoff");
            Ptr : constant String := Next_Reg (Ctx.E, "csp");
         begin
            Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx_64 & ", " & Img (Arr_TI.Comp_Stride));
            Emit_Inst (Ctx.E, Ptr & " = ptr_add.i64 " & Base_Ptr & ", " & Off);
            return Ptr;
         end;
      else
         return Emit_Elem_Ptr (Ctx, Elem_TI, Base_Ptr, Idx_64);
      end if;
   end Emit_Arr_Elem_Ptr;

   -- Evaluate prefix of an array operation, performing implicit dereference
   -- (and descriptor unpack for access-to-unconstrained-array) when needed.
   function Eval_Array_Prefix
     (Ctx       : Context;
      Pfx_Node  : Node_Id;
      As_LValue : Boolean) return Expr_Val
   is
      Pfx_Type : constant Node_Id := Get_Node (Pfx_Node).Sem_Type;
   begin
      if Node_Valid (Pfx_Type) and then Is_Access (Pfx_Type) then
         declare
            Ptr_Val : constant Expr_Val := Emit_Expr (Ctx, Pfx_Node);
            Des_T   : constant Node_Id  := Designated_Type (Pfx_Type);
            Des_TI  : constant Type_Info := Get_Type_Info (Ctx, Des_T);
            Out_Val : Expr_Val;
         begin
            Emit_Null_Check (Ctx, To_String (Ptr_Val.Reg));
            if Des_TI.Kind = TK_Unconstrained_Array
              or else (Node_Valid (Des_T) and then Is_Unconstrained (Des_T) and then Is_Array (Des_T))
            then
               Emit_Unpack_Arr_Desc (Ctx, To_String (Ptr_Val.Reg), Des_T, Out_Val);
               return Out_Val;
            else
               Out_Val.Kind     := EK_Addr;
               Out_Val.Reg      := Ptr_Val.Reg;
               Out_Val.Pir_Type := To_Unbounded_String ("ptr");
               Out_Val.Ada_Type := Des_T;
               Out_Val.Align    := Safe_Align (Des_TI.Align);
               Out_Val.NDims    := Des_TI.NDims;
               return Out_Val;
            end if;
         end;
      elsif As_LValue then
         return Emit_LValue (Ctx, Pfx_Node);
      else
         return Emit_Expr (Ctx, Pfx_Node);
      end if;
   end Eval_Array_Prefix;

   procedure Emit_Store_Scalar_To_Ptr
     (Ctx      : Context;
      Dst_Ptr  : String;
      Val      : Expr_Val;
      Dst_Type : Node_Id;
      Dst_TI   : Type_Info)
   is
      Conv_R    : constant String :=
        Emit_Typed_Scalar_Convert
          (Ctx         => Ctx,
           Val_Reg     => To_String (Val.Reg),
           Src_Type    => Val.Ada_Type,
           Src_Pir     => To_String (Val.Pir_Type),
           Dst_Type    => Dst_Type,
           Dst_Pir     => To_String (Dst_TI.Pir_Type),
           Check_Range => Ctx.Enable_Checks);
      Store_Pir : constant String := Elem_Storage_Pir_Type (Ctx, Dst_TI);
      Al        : constant Positive := Safe_Align (Elem_Storage_Align (Dst_TI));
      Final_R   : Unbounded_String := To_Unbounded_String (Conv_R);
   begin
      if Store_Pir /= To_String (Dst_TI.Pir_Type) then
         Final_R := To_Unbounded_String
           (Emit_Int_Convert (Ctx, Conv_R, To_String (Dst_TI.Pir_Type), Store_Pir, Dst_TI.Is_Unsigned));
      end if;
      Emit_Inst (Ctx.E, "store." & Store_Pir & " " & To_String (Final_R) & ", " & Dst_Ptr & ", align " & Img (Al));
   end Emit_Store_Scalar_To_Ptr;

   function Emit_Load_Scalar_From_Ptr
     (Ctx     : Context;
      Src_Ptr : String;
      Elem_TI : Type_Info) return String
   is
      Store_Pir : constant String   := Elem_Storage_Pir_Type (Ctx, Elem_TI);
      Al        : constant Positive := Safe_Align (Elem_Storage_Align (Elem_TI));
      Raw_R     : constant String   := Next_Reg (Ctx.E, "eld");
   begin
      Emit_Inst (Ctx.E, Raw_R & " = load." & Store_Pir & " " & Src_Ptr & ", align " & Img (Al));
      if Store_Pir /= To_String (Elem_TI.Pir_Type) then
         return Emit_Int_Convert (Ctx, Raw_R, Store_Pir, To_String (Elem_TI.Pir_Type), Elem_TI.Is_Unsigned);
      end if;
      return Raw_R;
   end Emit_Load_Scalar_From_Ptr;

   function Emit_Read_Bit
     (Ctx      : Context;
      Base_Ptr : String;
      Bit_Idx  : String) return String
   is
      Byte_Idx : constant String := Next_Reg (Ctx.E, "bidx");
      Bit_Off  : constant String := Next_Reg (Ctx.E, "boff");
      Bit_Off8 : constant String := Next_Reg (Ctx.E, "bo8");
      Bp       : constant String := Next_Reg (Ctx.E, "bptr");
      Bv       : constant String := Next_Reg (Ctx.E, "bval");
      Sh       : constant String := Next_Reg (Ctx.E, "bsh");
      Bit      : constant String := Next_Reg (Ctx.E, "bit");
   begin
      Emit_Inst (Ctx.E, Byte_Idx & " = shr.i64 " & Bit_Idx & ", 3");
      Emit_Inst (Ctx.E, Bit_Off & " = and.i64 " & Bit_Idx & ", 7");
      Emit_Inst (Ctx.E, Bit_Off8 & " = trunc.i8 " & Bit_Off);
      Emit_Inst (Ctx.E, Bp & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_Idx);
      Emit_Inst (Ctx.E, Bv & " = load.i8 " & Bp & ", align 1");
      Emit_Inst (Ctx.E, Sh & " = shr.i8 " & Bv & ", " & Bit_Off8);
      Emit_Inst (Ctx.E, Bit & " = and.i8 " & Sh & ", 1");
      return Bit;
   end Emit_Read_Bit;

   procedure Emit_Write_Bit
     (Ctx      : Context;
      Base_Ptr : String;
      Bit_Idx  : String;
      Bit_I8   : String)
   is
      Byte_Idx : constant String := Next_Reg (Ctx.E, "bidx");
      Bit_Off  : constant String := Next_Reg (Ctx.E, "boff");
      Bit_Off8 : constant String := Next_Reg (Ctx.E, "bo8");
      Bp       : constant String := Next_Reg (Ctx.E, "bptr");
      Old_B    : constant String := Next_Reg (Ctx.E, "bold");
      Mask     : constant String := Next_Reg (Ctx.E, "bmsk");
      Inv_Mask : constant String := Next_Reg (Ctx.E, "bimsk");
      Cleared  : constant String := Next_Reg (Ctx.E, "bclr");
      Clean_V  : constant String := Next_Reg (Ctx.E, "bv1");
      Sh_V     : constant String := Next_Reg (Ctx.E, "bshv");
      New_B    : constant String := Next_Reg (Ctx.E, "bnew");
   begin
      Emit_Inst (Ctx.E, Byte_Idx & " = shr.i64 " & Bit_Idx & ", 3");
      Emit_Inst (Ctx.E, Bit_Off & " = and.i64 " & Bit_Idx & ", 7");
      Emit_Inst (Ctx.E, Bit_Off8 & " = trunc.i8 " & Bit_Off);
      Emit_Inst (Ctx.E, Bp & " = ptr_add.i64 " & Base_Ptr & ", " & Byte_Idx);
      Emit_Inst (Ctx.E, Old_B & " = load.i8 " & Bp & ", align 1");
      Emit_Inst (Ctx.E, Mask & " = shl.i8 1, " & Bit_Off8);
      Emit_Inst (Ctx.E, Inv_Mask & " = not.i8 " & Mask);
      Emit_Inst (Ctx.E, Cleared & " = and.i8 " & Old_B & ", " & Inv_Mask);
      Emit_Inst (Ctx.E, Clean_V & " = and.i8 " & Bit_I8 & ", 1");
      Emit_Inst (Ctx.E, Sh_V & " = shl.i8 " & Clean_V & ", " & Bit_Off8);
      Emit_Inst (Ctx.E, New_B & " = or.i8 " & Cleared & ", " & Sh_V);
      Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & Bp & ", align 1");
   end Emit_Write_Bit;

   function Is_Choice_Range_Node (Ch : Node_Id) return Boolean is
      R : constant Node_Rec := Get_Node (Ch);
   begin
      if R.Elem_Kind = A_Definition then
         return (R.Def_Kind = A_Discrete_Range or else R.Def_Kind = A_Discrete_Subtype_Definition or else R.Def_Kind = A_Subtype_Indication or else R.Def_Kind = A_Constraint);
      end if;
      if R.Elem_Kind = An_Expression and then (R.Expr_Kind = An_Identifier or else R.Expr_Kind = A_Selected_Component) then
         declare
            Def_N : Node_Id := R.Sem_Def;
         begin
            if not Node_Valid (Def_N) and then R.Expr_Kind = A_Selected_Component and then Node_Valid (R.C2) then
               Def_N := Get_Node (R.C2).Sem_Def;
            end if;
            if Node_Valid (Def_N) then
               declare
                  D : constant Node_Id := Decl_Of_Def_Name (Def_N);
               begin
                  if Node_Valid (D) then
                     return (Get_Node (D).Decl_Kind in Asis.A_Type_Declaration or else Get_Node (D).Decl_Kind = A_Subtype_Declaration);
                  end if;
               end;
            end if;
         end;
      end if;
      return False;
   end Is_Choice_Range_Node;

   procedure Emit_Choice_Bounds_I64
     (Ctx    : Context;
      Ch     : Node_Id;
      Idx_T  : Node_Id;
      Lo_I64 : out Unbounded_String;
      Hi_I64 : out Unbounded_String)
   is
      R       : constant Node_Rec := Get_Node (Ch);
      Idx_Uns : Boolean := False;
   begin
      if Node_Valid (Idx_T) then
         Idx_Uns := Get_Type_Info (Ctx, Idx_T).Is_Unsigned;
      end if;
      if R.Elem_Kind = A_Definition then
         declare
            Pir_T, Lo_R, Hi_R : Unbounded_String;
            Has_Rep : constant Boolean := (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
         begin
            Emit_Discrete_Range (Ctx, Ch, Pir_T, Lo_R, Hi_R);
            if Has_Rep then
               declare
                  L_Pos : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T);
                  H_Pos : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T);
               begin
                  Lo_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, L_Pos, To_String (Pir_T), False));
                  Hi_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, H_Pos, To_String (Pir_T), False));
               end;
            else
               Lo_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_Uns));
               Hi_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_Uns));
            end if;
            return;
         end;
      end if;

      if Is_Choice_Range_Node (Ch) then
         declare
            Def_N : Node_Id := R.Sem_Def;
            T_Decl : Node_Id;
            Pir_T, Lo_R, Hi_R : Unbounded_String;
         begin
            if not Node_Valid (Def_N) and then R.Expr_Kind = A_Selected_Component and then Node_Valid (R.C2) then
               Def_N := Get_Node (R.C2).Sem_Def;
            end if;
            T_Decl := Decl_Of_Def_Name (Def_N);
            Emit_Type_Bounds (Ctx, T_Decl, Pir_T, Lo_R, Hi_R);
            declare
               U : constant Boolean := Get_Type_Info (Ctx, T_Decl).Is_Unsigned;
            begin
               if Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep then
                  declare
                     L_Pos : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T);
                     H_Pos : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T);
                  begin
                     Lo_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, L_Pos, To_String (Pir_T), False));
                     Hi_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, H_Pos, To_String (Pir_T), False));
                  end;
               else
                  Lo_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), U));
                  Hi_I64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), U));
               end if;
            end;
            return;
         end;
      end if;

      -- Single discrete choice expression
      declare
         V       : constant Expr_Val := Emit_Expr (Ctx, Ch, Idx_T);
         U       : Boolean := Idx_Uns;
         Eff_R_U : Unbounded_String := V.Reg;
         V64     : Unbounded_String;
      begin
         if Node_Valid (V.Ada_Type) then
            U := Get_Type_Info (Ctx, V.Ada_Type).Is_Unsigned;
         end if;
         if Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep then
            Eff_R_U := To_Unbounded_String
              (Emit_Enum_Rep_To_Pos (Ctx, To_String (V.Reg), To_String (V.Pir_Type), Idx_T));
         end if;
         V64    := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Eff_R_U), To_String (V.Pir_Type), U));
         Lo_I64 := V64;
         Hi_I64 := V64;
      end;
   end Emit_Choice_Bounds_I64;

   -- Get lower bound of index subtype for Dim (used for positional aggregates & string literals)
   function Emit_Index_Subtype_First_I64
     (Ctx   : Context;
      Arr_T : Node_Id;
      Dim   : Positive) return String
   is
   begin
      if Node_Valid (Arr_T) then
         declare
            TI : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
         begin
            if Dim <= TI.NDims and then TI.Dims (Dim).Is_Static then
               return Emit_Int_Const (Ctx, TI.Dims (Dim).First, "i64", "idxlo");
            end if;
            declare
               Idx_T : Node_Id := Nil_Node_Id;
            begin
               if Dim <= TI.NDims and then Node_Valid (TI.Dims (Dim).Idx_Type) then
                  Idx_T := TI.Dims (Dim).Idx_Type;
               else
                  Idx_T := Array_Index_Type (Arr_T, Dim);
               end if;
               if Node_Valid (Idx_T) then
                  declare
                     Pir_T, Lo_R, Hi_R : Unbounded_String;
                     Idx_TI            : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
                  begin
                     Emit_Type_Bounds (Ctx, Idx_T, Pir_T, Lo_R, Hi_R);
                     if Idx_TI.Has_Enum_Rep then
                        declare
                           L_Pos : constant String := Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T);
                        begin
                           return Emit_Widen_To_I64 (Ctx, L_Pos, To_String (Pir_T), False);
                        end;
                     end if;
                     return Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_TI.Is_Unsigned);
                  end;
               end if;
            end;
         end;
      end if;
      return Emit_Int_Const (Ctx, 1, "i64", "idxlo");
   end Emit_Index_Subtype_First_I64;

   -- =========================================================================
   -- Get_Array_Dim_Bounds
   -- =========================================================================

   procedure Get_Array_Dim_Bounds
     (Ctx       : Context;
      Arr       : Expr_Val;
      Dim       : Positive;
      First_Reg : out Unbounded_String;
      Last_Reg  : out Unbounded_String)
   is
   begin
      -- 1. Dynamic / slice / pre-populated bounds in Expr_Val
      if Dim <= Max_Array_Dims
        and then Length (Arr.First_Regs (Dim)) > 0
        and then Length (Arr.Last_Regs (Dim)) > 0
      then
         First_Reg := Arr.First_Regs (Dim);
         Last_Reg  := Arr.Last_Regs (Dim);
         return;
      end if;

      -- 2. Inspect Type_Info of Arr.Ada_Type
      if Node_Valid (Arr.Ada_Type) then
         declare
            TI : constant Type_Info := Get_Type_Info (Ctx, Arr.Ada_Type);
         begin
            if Dim <= TI.NDims then
               if TI.Dims (Dim).Is_Static then
                  First_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (Dim).First, "i64", "alo"));
                  Last_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, TI.Dims (Dim).Last, "i64", "ahi"));
                  return;
               end if;

               -- Dynamic constrained array subtype: walk subtypes / generic formals / derived types
               -- to find the index constraint or constrained array definition (e.g. Unchecked_Conversion
               -- Target formal subtype aliasing a dynamic packed BIT_ARRAY_TYPE!).
               declare
                  Cur_T : Node_Id := Arr.Ada_Type;
               begin
                  for Step in 1 .. 16 loop
                     exit when not Node_Valid (Cur_T);
                     declare
                        T_Rec  : constant Node_Rec := Get_Node (Cur_T);
                        View   : Node_Id := T_Rec.C2;
                        Next_T : Node_Id := Nil_Node_Id;
                     begin
                        if T_Rec.Elem_Kind = A_Definition and then T_Rec.Def_Kind = A_Type_Definition then
                           View := Cur_T;
                        end if;
                        if Node_Valid (View) then
                           declare
                              VR  : constant Node_Rec := Get_Node (View);
                              Rng : Node_Id := Nil_Node_Id;
                           begin
                              -- Direct An_Index_Constraint (when Cur_T is an inline A_Subtype_Indication)
                              if VR.Def_Kind = A_Constraint
                                and then VR.Constraint_Kind = An_Index_Constraint
                                and then Dim <= List_Length (VR.L1)
                              then
                                 Rng := List_Item (VR.L1, Dim);
                              -- Subtype_Declaration with Subtype_Indication + An_Index_Constraint
                              elsif VR.Def_Kind = A_Subtype_Indication
                                and then Node_Valid (VR.C2)
                                and then Get_Node (VR.C2).Constraint_Kind = An_Index_Constraint
                                and then Dim <= List_Length (Get_Node (VR.C2).L1)
                              then
                                 Rng := List_Item (Get_Node (VR.C2).L1, Dim);
                              -- Derived array type with index constraint: `type T is new Parent (Lo .. Hi);`
                              elsif VR.Def_Kind = A_Type_Definition
                                and then VR.Type_Kind = A_Derived_Type_Definition
                                and then Node_Valid (VR.C1)
                                and then Get_Node (VR.C1).Def_Kind = A_Subtype_Indication
                                and then Node_Valid (Get_Node (VR.C1).C2)
                                and then Get_Node (Get_Node (VR.C1).C2).Constraint_Kind = An_Index_Constraint
                                and then Dim <= List_Length (Get_Node (Get_Node (VR.C1).C2).L1)
                              then
                                 Rng := List_Item (Get_Node (Get_Node (VR.C1).C2).L1, Dim);
                              -- Ordinary Constrained_Array_Definition with dynamic discrete subtype definitions
                              elsif VR.Def_Kind = A_Type_Definition
                                and then VR.Type_Kind = A_Constrained_Array_Definition
                                and then Dim <= List_Length (VR.L1)
                              then
                                 Rng := List_Item (VR.L1, Dim);
                              end if;

                              if Node_Valid (Rng) then
                                 declare
                                    Pir_T, Lo_R, Hi_R : Unbounded_String;
                                    Idx_T   : constant Node_Id := TI.Dims (Dim).Idx_Type;
                                    Has_Rep : constant Boolean :=
                                      (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
                                    Is_U    : Boolean := False;
                                 begin
                                    if not Has_Rep and then Node_Valid (Idx_T) then
                                       Is_U := Get_Type_Info (Ctx, Idx_T).Is_Unsigned;
                                    end if;
                                    if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Rng) and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Hi, Rng) then
                                       First_Reg := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, Rng);
                                       Last_Reg  := Node_Str_Maps.Element (Ctx.Dyn_Sub_Hi, Rng);
                                       return;
                                    end if;
                                    Emit_Discrete_Range (Ctx, Rng, Pir_T, Lo_R, Hi_R);
                                    if Has_Rep then
                                       Lo_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T));
                                       Hi_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T));
                                    end if;
                                    First_Reg := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Is_U));
                                    Last_Reg  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Is_U));
                                    return;
                                 end;
                              elsif VR.Def_Kind = A_Subtype_Indication and then Node_Valid (VR.C1) then
                                 Next_T := Resolve_Type_Mark (VR.C1);
                              elsif VR.Def_Kind = A_Type_Definition
                                and then VR.Type_Kind = A_Derived_Type_Definition
                                and then Node_Valid (VR.C1)
                              then
                                 Next_T := Resolve_Type_Mark (VR.C1);
                              end if;
                           end;
                        end if;
                        if not Node_Valid (Next_T) then
                           if T_Rec.Elem_Kind = A_Definition and then T_Rec.Def_Kind = A_Subtype_Indication
                             and then Node_Valid (T_Rec.C1)
                           then
                              Next_T := Resolve_Type_Mark (T_Rec.C1);
                           elsif Full_Type_Decl (Cur_T) /= Cur_T then
                              Next_T := Full_Type_Decl (Cur_T);
                           end if;
                        end if;
                        exit when not Node_Valid (Next_T) or else Next_T = Cur_T;
                        Cur_T := Next_T;
                     end;
                  end loop;
               end;

               -- Fallback to Idx_Type bounds
               if Node_Valid (TI.Dims (Dim).Idx_Type) then
                  declare
                     Pir_T, Lo_R, Hi_R : Unbounded_String;
                     Idx_T             : constant Node_Id := TI.Dims (Dim).Idx_Type;
                     Idx_TI            : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
                  begin
                     Emit_Type_Bounds (Ctx, Idx_T, Pir_T, Lo_R, Hi_R);
                     if Idx_TI.Has_Enum_Rep then
                        Lo_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T));
                        Hi_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T));
                        First_Reg := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), False));
                        Last_Reg  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), False));
                     else
                        First_Reg := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_TI.Is_Unsigned));
                        Last_Reg  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_TI.Is_Unsigned));
                     end if;
                     return;
                  end;
               end if;
            end if;

            -- Fallback to Array_Index_Type query
            declare
               Idx_T : constant Node_Id := Array_Index_Type (Arr.Ada_Type, Dim);
            begin
               if Node_Valid (Idx_T) then
                  declare
                     Pir_T, Lo_R, Hi_R : Unbounded_String;
                     Idx_TI            : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
                  begin
                     Emit_Type_Bounds (Ctx, Idx_T, Pir_T, Lo_R, Hi_R);
                     if Idx_TI.Has_Enum_Rep then
                        Lo_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T));
                        Hi_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T));
                        First_Reg := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), False));
                        Last_Reg  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), False));
                     else
                        First_Reg := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_TI.Is_Unsigned));
                        Last_Reg  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_TI.Is_Unsigned));
                     end if;
                     return;
                  end;
               end if;
            end;
         end;
      end if;

      First_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "alo"));
      Last_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "ahi"));
   end Get_Array_Dim_Bounds;

   -- =========================================================================
   -- 64-bit Modular Index Helpers, Emit_Dim_Len_I64, Emit_Dim_Len_Checked_I64
   -- =========================================================================

   function Is_Unsigned_64_Idx (Ctx : Context; Idx_T : Node_Id) return Boolean is
      TI : Type_Info;
   begin
      if not Node_Valid (Idx_T) then
         return False;
      end if;
      TI := Get_Type_Info (Ctx, Idx_T);
      return (not TI.Has_Enum_Rep)
        and then (TI.Is_Unsigned or else TI.Is_Modular)
        and then To_String (TI.Pir_Type) = "i64";
   end Is_Unsigned_64_Idx;

   function Is_Dim_Unsigned_64 (Ctx : Context; Arr_Type : Node_Id; Dim : Positive) return Boolean is
      Idx_T : Node_Id := Nil_Node_Id;
      TI    : Type_Info;
   begin
      if Node_Valid (Arr_Type) then
         TI := Get_Type_Info (Ctx, Arr_Type);
         if Dim <= TI.NDims and then Node_Valid (TI.Dims (Dim).Idx_Type) then
            Idx_T := TI.Dims (Dim).Idx_Type;
         else
            Idx_T := Array_Index_Type (Arr_Type, Dim);
         end if;
      end if;
      return Is_Unsigned_64_Idx (Ctx, Idx_T);
   end Is_Dim_Unsigned_64;

   function Arr_Dim_Unsigned_Flags (Ctx : Context; Arr_Type : Node_Id) return Bool_Array is
      Res : Bool_Array := (others => False);
      TI  : Type_Info;
      ND  : Natural;
   begin
      if not Node_Valid (Arr_Type) then
         return Res;
      end if;
      TI := Get_Type_Info (Ctx, Arr_Type);
      ND := Natural'Min (Max_Array_Dims, TI.NDims);
      for D in 1 .. ND loop
         Res (D) := Is_Dim_Unsigned_64 (Ctx, Arr_Type, D);
      end loop;
      return Res;
   end Arr_Dim_Unsigned_Flags;

   function Emit_Dim_Len_I64
     (Ctx            : Context;
      First_64       : String;
      Last_64        : String;
      Is_Unsigned_64 : Boolean := False) return String
   is
      Cmp  : constant String := A95_Containers.Sel_Str (Is_Unsigned_64, "cmp_ge_u.i64 ", "cmp_ge_s.i64 ");
      Ge   : constant String := Next_Reg (Ctx.E, "lge");
      Diff : constant String := Next_Reg (Ctx.E, "ldif");
      Len1 : constant String := Next_Reg (Ctx.E, "llen");
      Res  : constant String := Next_Reg (Ctx.E, "dlen");
   begin
      Emit_Inst (Ctx.E, Ge & " = " & Cmp & Last_64 & ", " & First_64);
      Emit_Inst (Ctx.E, Diff & " = sub.i64 " & Last_64 & ", " & First_64);
      Emit_Inst (Ctx.E, Len1 & " = add.i64 " & Diff & ", 1");
      Emit_Inst (Ctx.E, Res & " = select.i64 " & Ge & ", " & Len1 & ", 0");
      return Res;
   end Emit_Dim_Len_I64;

   function Emit_Dim_Len_Checked_I64
     (Ctx            : Context;
      First_64       : String;
      Last_64        : String;
      Exc_Tag        : String := "";
      Is_Unsigned_64 : Boolean := False) return String
   is
      Cmp  : constant String := A95_Containers.Sel_Str (Is_Unsigned_64, "cmp_ge_u.i64 ", "cmp_ge_s.i64 ");
      Ge   : constant String := Next_Reg (Ctx.E, "dlcg");
      D64  : constant String := Next_Reg (Ctx.E, "dlcd");
      N64  : constant String := Next_Reg (Ctx.E, "dlcn");
      Res  : constant String := Next_Reg (Ctx.E, "dlcr");
   begin
      Emit_Inst (Ctx.E, Ge  & " = " & Cmp & Last_64 & ", " & First_64);
      Emit_Inst (Ctx.E, D64 & " = sub.i64 " & Last_64 & ", " & First_64);
      if Ctx.Enable_Checks then
         declare
            Ovf : constant String := Next_Reg (Ctx.E, "dlco");
            Bad : constant String := Next_Reg (Ctx.E, "dlcb");
         begin
            -- If Last >= First and unsigned (Last - First) >= i64'Last, then (Last - First + 1) >= 2^63 overflows i64.
            Emit_Inst (Ctx.E, Ovf & " = cmp_ge_u.i64 " & D64 & ", 9223372036854775807");
            Emit_Inst (Ctx.E, Bad & " = and.i8 " & Ge & ", " & Ovf);
            if Exc_Tag'Length > 0 then
               Emit_Check_Fail_If (Ctx, Bad, Exc_Tag);
            else
               Emit_Check_Fail_If (Ctx, Bad, Storage_Error_Tag (Ctx));
            end if;
         end;
      end if;
      Emit_Inst (Ctx.E, N64 & " = add.i64 " & D64 & ", 1");
      Emit_Inst (Ctx.E, Res & " = select.i64 " & Ge & ", " & N64 & ", 0");
      return Res;
   end Emit_Dim_Len_Checked_I64;

   function Emit_Packed_Byte_Size (Ctx : Context; Total_Bits_I64 : String) return String is
      P7 : constant String := Next_Reg (Ctx.E, "pkp7");
      Bs : constant String := Next_Reg (Ctx.E, "pkbs");
   begin
      Emit_Inst (Ctx.E, P7 & " = add.i64 " & Total_Bits_I64 & ", 7");
      Emit_Inst (Ctx.E, Bs & " = shr.i64 " & P7 & ", 3");
      return Bs;
   end Emit_Packed_Byte_Size;

   -- =========================================================================
   -- Emit_Array_Byte_Size (super-null-safe & overflow-checked -> Storage_Error)
   -- =========================================================================

   procedure Emit_Array_Byte_Size
     (Ctx            : Context;
      Firsts         : Str_Array;
      Lasts          : Str_Array;
      NDims          : Natural;
      Elem_Sz        : Natural;
      Tot_Elems      : out Unbounded_String;
      Tot_Bytes      : out Unbounded_String;
      Is_Unsigned_64 : Bool_Array := (others => False);
      Is_Bit_Packed  : Boolean := False)
   is
      ND    : constant Natural := Natural'Min (NDims, Max_Array_Dims);
      Any_Z : Unbounded_String;
   begin
      if ND = 0 then
         Tot_Elems := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "nelem"));
         Tot_Bytes := Tot_Elems;
         return;
      end if;

      if ND = 1 then
         declare
            Len1 : constant String :=
              Emit_Dim_Len_Checked_I64
                (Ctx, To_String (Firsts (1)), To_String (Lasts (1)),
                 Storage_Error_Tag (Ctx), Is_Unsigned_64 (1));
         begin
            Tot_Elems := To_Unbounded_String (Len1);
            if Is_Bit_Packed then
               Tot_Bytes := To_Unbounded_String (Emit_Packed_Byte_Size (Ctx, Len1));
            elsif Elem_Sz = 0 then
               Tot_Bytes := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "nbytes"));
            elsif Elem_Sz = 1 then
               Tot_Bytes := To_Unbounded_String (Len1);
            else
               declare
                  Byt : constant String := Next_Reg (Ctx.E, "nbytes");
                  Ovf : constant String := Next_Reg (Ctx.E, "asov");
               begin
                  Emit_Inst (Ctx.E, Byt & ", " & Ovf & " = mul_ovf_s.i64 " & Len1 & ", " & Img (Elem_Sz));
                  if Ctx.Enable_Checks then
                     Emit_Check_Fail_If (Ctx, Ovf, Storage_Error_Tag (Ctx));
                  end if;
                  Tot_Bytes := To_Unbounded_String (Byt);
               end;
            end if;
         end;
      else
         -- Super-null safe: check if ANY dimension is null (Last < First) BEFORE checking dim-length overflow!
         for D in 1 .. ND loop
            declare
               CmpLt : constant String := A95_Containers.Sel_Str (Is_Unsigned_64 (D), "cmp_lt_u.i64 ", "cmp_lt_s.i64 ");
               IsZ   : constant String := Next_Reg (Ctx.E, "asz");
            begin
               Emit_Inst (Ctx.E, IsZ & " = " & CmpLt & To_String (Lasts (D)) & ", " & To_String (Firsts (D)));
               if D = 1 then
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
            Cur := To_Unbounded_String
              (Emit_Dim_Len_Checked_I64
                 (Ctx, To_String (Firsts (1)), To_String (Lasts (1)),
                  Storage_Error_Tag (Ctx), Is_Unsigned_64 (1)));
            for D in 2 .. ND loop
               declare
                  DL  : constant String :=
                    Emit_Dim_Len_Checked_I64
                      (Ctx, To_String (Firsts (D)), To_String (Lasts (D)),
                       Storage_Error_Tag (Ctx), Is_Unsigned_64 (D));
                  M   : constant String := Next_Reg (Ctx.E, "nelem");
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
            elsif Elem_Sz = 0 then
               Byt_R := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "nbytes"));
            elsif Elem_Sz = 1 then
               Byt_R := Cur;
            else
               declare
                  Byt  : constant String := Next_Reg (Ctx.E, "nbytes");
                  OvfB : constant String := Next_Reg (Ctx.E, "asob");
               begin
                  Emit_Inst (Ctx.E, Byt & ", " & OvfB & " = mul_ovf_s.i64 " & To_String (Cur) & ", " & Img (Elem_Sz));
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
   end Emit_Array_Byte_Size;

   -- =========================================================================
   -- Emit_Indexed_Component
   -- =========================================================================

   function Emit_Indexed_Component
     (Ctx       : Context;
      Node      : Node_Id;
      As_LValue : Boolean := False) return Expr_Val
   is
      Rec       : constant Node_Rec  := Get_Node (Node);
      Arr_Val   : constant Expr_Val  := Eval_Array_Prefix (Ctx, Rec.C1, As_LValue);
      Arr_Type  : Node_Id;
      Arr_TI    : Type_Info;
      Elem_Type : Node_Id;
      Elem_TI   : Type_Info;
      N_Idx     : constant Natural   := List_Length (Rec.L1);
      Lin_Idx   : Unbounded_String;
      Res       : Expr_Val;
   begin
      if Node_Valid (Arr_Val.Ada_Type) then
         Arr_Type := Arr_Val.Ada_Type;
      else
         Arr_Type := Get_Node (Rec.C1).Sem_Type;
      end if;
      Arr_TI := Get_Type_Info (Ctx, Arr_Type);
      if Node_Valid (Arr_TI.Elem_Type)
        and then Get_Node (Arr_TI.Elem_Type).Elem_Kind = A_Definition
        and then Get_Node (Arr_TI.Elem_Type).Def_Kind = A_Subtype_Indication
        and then Node_Valid (Get_Node (Arr_TI.Elem_Type).C2)
      then
         Elem_Type := Arr_TI.Elem_Type;
      elsif Node_Valid (Rec.Sem_Type) then
         Elem_Type := Rec.Sem_Type;
      else
         Elem_Type := Array_Component_Type (Arr_Type);
      end if;
      Elem_TI := Get_Type_Info (Ctx, Elem_Type);

      for D in 1 .. N_Idx loop
         declare
            Lo_D, Hi_D  : Unbounded_String;
            Idx_Node    : constant Node_Id  := List_Item (Rec.L1, D);
            Idx_Val     : constant Expr_Val := Emit_Expr (Ctx, Idx_Node);
            Dim_Idx_T   : Node_Id;
            Idx_Has_Rep : Boolean;
            Idx_Reg_U   : Unbounded_String;
            Idx_Uns     : Boolean := False;
            Idx_U64     : Boolean;
            Idx_64_U    : Unbounded_String;
            Rel         : constant String   := Next_Reg (Ctx.E, "irel");
         begin
            if D <= Arr_TI.NDims and then Node_Valid (Arr_TI.Dims (D).Idx_Type) then
               Dim_Idx_T := Arr_TI.Dims (D).Idx_Type;
            else
               Dim_Idx_T := Array_Index_Type (Arr_Type, D);
            end if;
            Idx_Has_Rep := Node_Valid (Dim_Idx_T) and then Get_Type_Info (Ctx, Dim_Idx_T).Has_Enum_Rep;
            if Idx_Has_Rep then
               Idx_Reg_U := To_Unbounded_String
                 (Emit_Enum_Rep_To_Pos (Ctx, To_String (Idx_Val.Reg), To_String (Idx_Val.Pir_Type), Dim_Idx_T));
            else
               Idx_Reg_U := Idx_Val.Reg;
               if Node_Valid (Idx_Val.Ada_Type) then
                  Idx_Uns := Get_Type_Info (Ctx, Idx_Val.Ada_Type).Is_Unsigned;
               end if;
            end if;
            Idx_U64  := Is_Unsigned_64_Idx (Ctx, Dim_Idx_T);
            Idx_64_U := To_Unbounded_String
              (Emit_Widen_To_I64 (Ctx, To_String (Idx_Reg_U), To_String (Idx_Val.Pir_Type), Idx_Uns));
            Get_Array_Dim_Bounds (Ctx, Arr_Val, D, Lo_D, Hi_D);

            if Ctx.Enable_Checks then
               declare
                  Cmp_Lt : constant String := A95_Containers.Sel_Str (Idx_U64, "cmp_lt_u.i64 ", "cmp_lt_s.i64 ");
                  Cmp_Gt : constant String := A95_Containers.Sel_Str (Idx_U64, "cmp_gt_u.i64 ", "cmp_gt_s.i64 ");
                  Bad_Lo : constant String := Next_Reg (Ctx.E, "blo");
                  Bad_Hi : constant String := Next_Reg (Ctx.E, "bhi");
                  OOB    : constant String := Next_Reg (Ctx.E, "boob");
               begin
                  Emit_Inst (Ctx.E, Bad_Lo & " = " & Cmp_Lt & To_String (Idx_64_U) & ", " & To_String (Lo_D));
                  Emit_Inst (Ctx.E, Bad_Hi & " = " & Cmp_Gt & To_String (Idx_64_U) & ", " & To_String (Hi_D));
                  Emit_Inst (Ctx.E, OOB & " = or.i8 " & Bad_Lo & ", " & Bad_Hi);
                  Emit_Check_Fail_If (Ctx, OOB, "array index check");
               end;
            end if;

            Emit_Inst (Ctx.E, Rel & " = sub.i64 " & To_String (Idx_64_U) & ", " & To_String (Lo_D));
            if D = 1 then
               Lin_Idx := To_Unbounded_String (Rel);
            else
               declare
                  DLen   : constant String := Emit_Dim_Len_I64 (Ctx, To_String (Lo_D), To_String (Hi_D), Idx_U64);
                  Scaled : constant String := Next_Reg (Ctx.E, "ilin");
                  Sum    : constant String := Next_Reg (Ctx.E, "ilin");
               begin
                  Emit_Inst (Ctx.E, Scaled & " = mul.i64 " & To_String (Lin_Idx) & ", " & DLen);
                  Emit_Inst (Ctx.E, Sum & " = add.i64 " & Scaled & ", " & Rel);
                  Lin_Idx := To_Unbounded_String (Sum);
               end;
            end if;
         end;
      end loop;

      if N_Idx = 0 then
         Lin_Idx := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "ilin"));
      end if;

      -- Bit-packed array element
      if Arr_TI.Is_Bit_Packed then
         if Arr_Val.Is_Bit_Packed and then Length (Arr_Val.Bit_Idx_Reg) > 0 then
            declare
               Adj : constant String := Next_Reg (Ctx.E, "bpo");
            begin
               Emit_Inst (Ctx.E, Adj & " = add.i64 " & To_String (Arr_Val.Bit_Idx_Reg) & ", " & To_String (Lin_Idx));
               Lin_Idx := To_Unbounded_String (Adj);
            end;
         end if;
         if As_LValue then
            Res.Kind          := EK_Addr;
            Res.Reg           := Arr_Val.Reg;
            Res.Pir_Type      := To_Unbounded_String ("ptr");
            Res.Ada_Type      := Elem_Type;
            Res.Align         := 1;
            Res.Is_Bit_Packed := True;
            Res.Bit_Idx_Reg   := Lin_Idx;
            return Res;
         else
            declare
               Bit_V : constant String := Emit_Read_Bit (Ctx, To_String (Arr_Val.Reg), To_String (Lin_Idx));
               Val_R : Unbounded_String := To_Unbounded_String (Bit_V);
            begin
               if To_String (Elem_TI.Pir_Type) /= "i8" then
                  Val_R := To_Unbounded_String
                    (Emit_Int_Convert (Ctx, Bit_V, "i8", To_String (Elem_TI.Pir_Type), True));
               end if;
               Res.Kind     := EK_Scalar;
               Res.Reg      := Val_R;
               Res.Pir_Type := Elem_TI.Pir_Type;
               Res.Ada_Type := Elem_Type;
               Res.Align    := Safe_Align (Elem_TI.Align);
               return Res;
            end;
         end if;
      end if;

      -- Standard addressable element
      declare
         Elem_Ptr : constant String := Emit_Arr_Elem_Ptr (Ctx, Arr_TI, Elem_TI, To_String (Arr_Val.Reg), To_String (Lin_Idx));
      begin
         if As_LValue then
            Res.Kind     := EK_Addr;
            Res.Reg      := To_Unbounded_String (Elem_Ptr);
            Res.Pir_Type := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, Elem_TI));
            Res.Ada_Type := Elem_Type;
            -- Preserve constrained scalar component subtype indication (e.g. array (1..2) of Integer range 1..N)
            if Elem_TI.Kind = TK_Scalar and then Node_Valid (Arr_Type) then
               declare
                  FT : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Base_Type_Decl (Arr_Type)));
               begin
                  if Node_Valid (FT) and then Node_Valid (Get_Node (FT).C2)
                    and then Get_Node (Get_Node (FT).C2).Elem_Kind = A_Definition
                    and then Get_Node (Get_Node (FT).C2).Def_Kind = A_Type_Definition
                    and then (Get_Node (Get_Node (FT).C2).Type_Kind = A_Constrained_Array_Definition or else Get_Node (Get_Node (FT).C2).Type_Kind = An_Unconstrained_Array_Definition)
                    and then Node_Valid (Get_Node (Get_Node (FT).C2).C1)
                  then
                     declare
                        C1 : Node_Id := Get_Node (Get_Node (FT).C2).C1;
                     begin
                        if Get_Node (C1).Elem_Kind = A_Definition
                          and then Get_Node (C1).Def_Kind = A_Component_Definition
                          and then Node_Valid (Get_Node (C1).C1)
                        then
                           C1 := Get_Node (C1).C1;
                        end if;
                        if Get_Node (C1).Elem_Kind = A_Definition
                          and then Get_Node (C1).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (C1).C2)
                        then
                           Res.Ada_Type := C1;
                        end if;
                     end;
                  end if;
               end;
            end if;
            Res.Align    := Safe_Align (Elem_Storage_Align (Elem_TI));
            Res.NDims    := Elem_TI.NDims;
            return Res;
         elsif Elem_TI.Kind = TK_Scalar then
            declare
               V_Reg : constant String := Emit_Load_Scalar_From_Ptr (Ctx, Elem_Ptr, Elem_TI);
            begin
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (V_Reg);
               Res.Pir_Type := Elem_TI.Pir_Type;
               Res.Ada_Type := Elem_Type;
               Res.Align    := Safe_Align (Elem_TI.Align);
               return Res;
            end;
         else
            if Elem_TI.Kind = TK_Fat_Subp then
               Res.Kind := EK_Fat_Subp;
            else
               Res.Kind := EK_Addr;
            end if;
            Res.Reg      := To_Unbounded_String (Elem_Ptr);
            Res.Pir_Type := To_Unbounded_String ("ptr");
            Res.Ada_Type := Elem_Type;
            Res.Align    := Safe_Align (Elem_TI.Align);
            Res.NDims    := Elem_TI.NDims;
            return Res;
         end if;
      end;
   end Emit_Indexed_Component;

   -- =========================================================================
   -- Emit_Slice
   -- =========================================================================

   function Emit_Slice (Ctx : Context; Node : Node_Id) return Expr_Val is
      Rec         : constant Node_Rec := Get_Node (Node);
      Arr_Val     : constant Expr_Val := Eval_Array_Prefix (Ctx, Rec.C1, As_LValue => False);
      Arr_Type    : Node_Id;
      Arr_TI      : Type_Info;
      Elem_Type   : Node_Id;
      Elem_TI     : Type_Info;
      Idx_T       : Node_Id;
      Idx_Has_Rep : Boolean;
      Idx_Uns     : Boolean := False;
      Pfx_Lo      : Unbounded_String;
      Pfx_Hi      : Unbounded_String;
      Rng_Pir     : Unbounded_String;
      Sl_Lo_Raw   : Unbounded_String;
      Sl_Hi_Raw   : Unbounded_String;
      Res         : Expr_Val;
   begin
      if Node_Valid (Arr_Val.Ada_Type) then
         Arr_Type := Arr_Val.Ada_Type;
      else
         Arr_Type := Get_Node (Rec.C1).Sem_Type;
      end if;
      Arr_TI      := Get_Type_Info (Ctx, Arr_Type);
      Elem_Type   := Array_Component_Type (Arr_Type);
      Elem_TI     := Get_Type_Info (Ctx, Elem_Type);
      Idx_T       := Array_Index_Type (Arr_Type, 1);
      Idx_Has_Rep := Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep;
      if not Idx_Has_Rep and then Node_Valid (Idx_T) then
         Idx_Uns := Get_Type_Info (Ctx, Idx_T).Is_Unsigned;
      end if;
      Get_Array_Dim_Bounds (Ctx, Arr_Val, 1, Pfx_Lo, Pfx_Hi);
      Emit_Discrete_Range (Ctx, Rec.C2, Rng_Pir, Sl_Lo_Raw, Sl_Hi_Raw);

      declare
         Lo_Eff_U : Unbounded_String := Sl_Lo_Raw;
         Hi_Eff_U : Unbounded_String := Sl_Hi_Raw;
      begin
         if Idx_Has_Rep then
            Lo_Eff_U := To_Unbounded_String
              (Emit_Enum_Rep_To_Pos (Ctx, To_String (Sl_Lo_Raw), To_String (Rng_Pir), Idx_T));
            Hi_Eff_U := To_Unbounded_String
              (Emit_Enum_Rep_To_Pos (Ctx, To_String (Sl_Hi_Raw), To_String (Rng_Pir), Idx_T));
         end if;
         declare
            Sl_Lo    : constant String := Emit_Widen_To_I64 (Ctx, To_String (Lo_Eff_U), To_String (Rng_Pir), Idx_Uns);
            Sl_Hi    : constant String := Emit_Widen_To_I64 (Ctx, To_String (Hi_Eff_U), To_String (Rng_Pir), Idx_Uns);
            Idx_U64  : constant Boolean := Is_Unsigned_64_Idx (Ctx, Idx_T);
            Cmp_Le   : constant String := A95_Containers.Sel_Str (Idx_U64, "cmp_le_u.i64 ", "cmp_le_s.i64 ");
            Cmp_Lt   : constant String := A95_Containers.Sel_Str (Idx_U64, "cmp_lt_u.i64 ", "cmp_lt_s.i64 ");
            Cmp_Gt   : constant String := A95_Containers.Sel_Str (Idx_U64, "cmp_gt_u.i64 ", "cmp_gt_s.i64 ");
            Non_Null : constant String := Next_Reg (Ctx.E, "snn");
            Off_Raw  : constant String := Next_Reg (Ctx.E, "soff");
            Off      : constant String := Next_Reg (Ctx.E, "soff");
            Sl_Ptr   : Unbounded_String;
         begin
            Emit_Inst (Ctx.E, Non_Null & " = " & Cmp_Le & Sl_Lo & ", " & Sl_Hi);

            -- Non-null slice must lie within prefix bounds (RM 4.1.2(7))
            if Ctx.Enable_Checks then
               declare
                  Bad_Lo  : constant String := Next_Reg (Ctx.E, "sblo");
                  Bad_Hi  : constant String := Next_Reg (Ctx.E, "sbhi");
                  Bad_Any : constant String := Next_Reg (Ctx.E, "sbad");
                  Fail    : constant String := Next_Reg (Ctx.E, "sfail");
               begin
                  Emit_Inst (Ctx.E, Bad_Lo & " = " & Cmp_Lt & Sl_Lo & ", " & To_String (Pfx_Lo));
                  Emit_Inst (Ctx.E, Bad_Hi & " = " & Cmp_Gt & Sl_Hi & ", " & To_String (Pfx_Hi));
                  Emit_Inst (Ctx.E, Bad_Any & " = or.i8 " & Bad_Lo & ", " & Bad_Hi);
                  Emit_Inst (Ctx.E, Fail & " = and.i8 " & Non_Null & ", " & Bad_Any);
                  Emit_Check_Fail_If (Ctx, Fail, "slice bounds check");
               end;
            end if;

            Emit_Inst (Ctx.E, Off_Raw & " = sub.i64 " & Sl_Lo & ", " & To_String (Pfx_Lo));
            Emit_Inst (Ctx.E, Off & " = select.i64 " & Non_Null & ", " & Off_Raw & ", 0");

            if Arr_TI.Is_Bit_Packed then
               -- Bit-packed Boolean array slice: preserve base buffer ptr & track exact bit offset!
               declare
                  Bit_Off : Unbounded_String := To_Unbounded_String (Off);
               begin
                  if Arr_Val.Is_Bit_Packed and then Length (Arr_Val.Bit_Idx_Reg) > 0 then
                     declare
                        Sum_B : constant String := Next_Reg (Ctx.E, "sbo");
                     begin
                        Emit_Inst (Ctx.E, Sum_B & " = add.i64 " & To_String (Arr_Val.Bit_Idx_Reg) & ", " & Off);
                        Bit_Off := To_Unbounded_String (Sum_B);
                     end;
                  end if;
                  Res.Kind           := EK_Slice;
                  Res.Reg            := Arr_Val.Reg;
                  Res.Pir_Type       := To_Unbounded_String ("ptr");
                  if Node_Valid (Rec.Sem_Type) then
                     Res.Ada_Type := Rec.Sem_Type;
                  else
                     Res.Ada_Type := Arr_Type;
                  end if;
                  Res.Align          := 1;
                  Res.NDims          := 1;
                  Res.First_Regs (1) := To_Unbounded_String (Sl_Lo);
                  Res.Last_Regs (1)  := To_Unbounded_String (Sl_Hi);
                  Res.Is_Bit_Packed  := True;
                  Res.Bit_Idx_Reg    := Bit_Off;
                  return Res;
               end;
            end if;

            Sl_Ptr := To_Unbounded_String (Emit_Arr_Elem_Ptr (Ctx, Arr_TI, Elem_TI, To_String (Arr_Val.Reg), Off));

            Res.Kind           := EK_Slice;
            Res.Reg            := Sl_Ptr;
            Res.Pir_Type       := To_Unbounded_String ("ptr");
            if Node_Valid (Rec.Sem_Type) then
               Res.Ada_Type := Rec.Sem_Type;
            else
               Res.Ada_Type := Arr_Type;
            end if;
            Res.Align          := Safe_Align (Elem_TI.Align);
            Res.NDims          := 1;
            Res.First_Regs (1) := To_Unbounded_String (Sl_Lo);
            Res.Last_Regs (1)  := To_Unbounded_String (Sl_Hi);
            return Res;
         end;
      end;
   end Emit_Slice;

   -- =========================================================================
   -- Emit_String_Literal
   -- =========================================================================

   function Emit_String_Literal
     (Ctx         : Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Text     : constant String   := Decode_Ada_String_Lit (Name_Text (Rec.Name));
      Len      : constant Natural  := Text'Length;
      Arr_T    : Node_Id;
      Arr_TI   : Type_Info;
      Elem_T   : Node_Id;
      Elem_TI  : Type_Info;
      Elem_Sz  : Natural;
      Sym_Id   : constant Natural  := Next_Sym_Id (Ctx.E);
      Sym_Name : constant String   := "@__ada_str_" & Img (Sym_Id);
      Ptr_Reg  : constant String   := Next_Reg (Ctx.E, "strp");
      First_64_U : Unbounded_String;
      Last_64  : constant String   := Next_Reg (Ctx.E, "slast");
      Res      : Expr_Val;
      Is_Slice_Assign_RHS : constant Boolean :=
        Node_Valid (Rec.Parent)
        and then Get_Node (Rec.Parent).Elem_Kind = A_Statement
        and then Asis."=" (Get_Node (Rec.Parent).Stmt_Kind, Asis.An_Assignment_Statement)
        and then Get_Node (Rec.Parent).C2 = Node
        and then Node_Valid (Get_Node (Rec.Parent).C1)
        and then Get_Node (Get_Node (Rec.Parent).C1).Expr_Kind = A_Slice;

      function Compute_Str_First_I64 return String is
      begin
         -- RM 4.2(9) & 4.3.3(24): For a constrained array subtype (including dynamic ones
         -- like `type TA51 is array (Integer range Ident_Int(11)..Ident_Int(10)) of Character`),
         -- the lower bound is the subtype's actual First bound, NOT Integer'First!
         if Node_Valid (Arr_T) and then Arr_TI.Kind = TK_Constrained_Array and then Arr_TI.NDims >= 1 then
            declare
               Dummy  : Expr_Val;
               Lo, Hi : Unbounded_String;
            begin
               Dummy.Ada_Type := Arr_T;
               Dummy.NDims    := Arr_TI.NDims;
               Get_Array_Dim_Bounds (Ctx, Dummy, 1, Lo, Hi);
               if Length (Lo) > 0 then
                  return To_String (Lo);
               end if;
            end;
         end if;
         return Emit_Index_Subtype_First_I64 (Ctx, Arr_T, 1);
      end Compute_Str_First_I64;
   begin
      if Node_Valid (Target_Type) then
         Arr_T := Target_Type;
      elsif Node_Valid (Rec.Sem_Type) then
         Arr_T := Rec.Sem_Type;
      else
         Arr_T := Ctx.Sem.Std.String_Decl;
      end if;
      Arr_TI := Get_Type_Info (Ctx, Arr_T);
      if Node_Valid (Arr_TI.Elem_Type)
        and then Get_Node (Arr_TI.Elem_Type).Elem_Kind = A_Definition
        and then Get_Node (Arr_TI.Elem_Type).Def_Kind = A_Subtype_Indication
        and then Node_Valid (Get_Node (Arr_TI.Elem_Type).C2)
      then
         Elem_T := Arr_TI.Elem_Type;
      elsif Node_Valid (Arr_T) then
         Elem_T := Array_Component_Type (Arr_T);
      else
         Elem_T := Ctx.Sem.Std.Character_Decl;
      end if;
      Elem_TI    := Get_Type_Info (Ctx, Elem_T);
      Elem_Sz    := Elem_Storage_Size (Elem_TI);
      First_64_U := To_Unbounded_String (Compute_Str_First_I64);
      declare
         First_64 : constant String := To_String (First_64_U);
      begin
      if Elem_Sz <= 1 and then not Elem_TI.Has_Enum_Rep and then
        (not Node_Valid (Elem_T)
         or else Root_Type_Decl (Base_Type_Decl (Elem_T)) = Ctx.Sem.Std.Character_Decl)
      then
         Add_Data_Decl
           (Ctx.E,
            Sym_Name,
            Sym_Name & " = data align 1 { """ & Escape_Pir_String (Text) & """, 0 }");
      else
         declare
            Elem_Pir : constant String   := Elem_Storage_Pir_Type (Ctx, Elem_TI);
            Al       : constant Positive := Safe_Align (Elem_Storage_Align (Elem_TI));
            Buf      : Unbounded_String;
         begin
            Append (Buf, Sym_Name & " = data align " & Img (Al) & " { ");
            for I in Text'Range loop
               declare
                  Code : constant Integer_64 := Lookup_Char_Enum_Pos (Ctx, Elem_T, Text (I));
               begin
                  Append (Buf, Elem_Pir & " " & Img (Long_Long_Integer (Code)) & ", ");
               end;
            end loop;
            Append (Buf, Elem_Pir & " 0 }");
            Add_Data_Decl (Ctx.E, Sym_Name, To_String (Buf));
         end;
      end if;

      Emit_Inst (Ctx.E, Ptr_Reg & " = addr " & Sym_Name);

      -- RM 4.2(10): Check string literal characters against constrained component subtype
      if Ctx.Enable_Checks and then Len > 0 and then Node_Valid (Elem_T) then
         declare
            Base_E : constant Node_Id := Base_Type_Decl (Elem_T);
         begin
            if Node_Valid (Base_E) and then Elem_T /= Base_E then
               declare
                  Has_Static : Boolean := False;
                  Lo_Pos     : Integer_64 := 0;
                  Hi_Pos     : Integer_64 := 0;
               begin
                  if Ctx.Sem /= null and then Has_Sem (Elem_T) then
                     declare
                        SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Elem_T);
                     begin
                        if SI.Has_Static_Lo and then SI.Has_Static_Hi
                          and then SI.Static_Lo.Kind = A95_Univ.SV_Enum
                          and then SI.Static_Hi.Kind = A95_Univ.SV_Enum
                        then
                           Has_Static := True;
                           Lo_Pos     := SI.Static_Lo.Enum_Pos;
                           Hi_Pos     := SI.Static_Hi.Enum_Pos;
                        end if;
                     end;
                  end if;
                  if Has_Static and then not Elem_TI.Has_Enum_Rep then
                     declare
                        Root_E      : constant Node_Id := Root_Type_Decl (Base_E);
                        Is_Std_Char : constant Boolean :=
                          Ctx.Sem /= null
                          and then (Root_E = Ctx.Sem.Std.Character_Decl
                                    or else Root_E = Ctx.Sem.Std.Wide_Char_Decl);
                        Out_Of_Rng  : Boolean := False;
                     begin
                        for I in Text'Range loop
                           declare
                              Pos : Integer_64;
                           begin
                              if Is_Std_Char then
                                 Pos := Integer_64 (Character'Pos (Text (I)));
                              else
                                 Pos := Lookup_Char_Enum_Pos (Ctx, Elem_T, Text (I));
                              end if;
                              if Pos < Lo_Pos or else Pos > Hi_Pos then
                                 Out_Of_Rng := True;
                                 exit;
                              end if;
                           end;
                        end loop;
                        if Out_Of_Rng then
                           Emit_Check_Fail_If
                             (Ctx, Emit_Int_Const (Ctx, 1, "i8", "sbad"), Constraint_Error_Tag (Ctx));
                        end if;
                     end;
                  else
                     declare
                        Elem_Pir : constant String := To_String (Elem_TI.Pir_Type);
                        Min_Code : Integer_64 := Integer_64'Last;
                        Max_Code : Integer_64 := Integer_64'First;
                     begin
                        for I in Text'Range loop
                           declare
                              C : constant Integer_64 := Lookup_Char_Enum_Pos (Ctx, Elem_T, Text (I));
                           begin
                              if C < Min_Code then
                                 Min_Code := C;
                              end if;
                              if C > Max_Code then
                                 Max_Code := C;
                              end if;
                           end;
                        end loop;
                        Emit_Range_Check (Ctx, Emit_Int_Const (Ctx, Min_Code, Elem_Pir, "scl"), Elem_Pir, Elem_T);
                        if Max_Code /= Min_Code then
                           Emit_Range_Check (Ctx, Emit_Int_Const (Ctx, Max_Code, Elem_Pir, "sch"), Elem_Pir, Elem_T);
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- RM 4.2(9) & AI95-00138: For a null string literal, upper bound is Index_Subtype'Pred(First).
      -- If Index_Subtype'First = Index_Base_Type'First (e.g. modular 0, or enum/int base min), raise Constraint_Error.
      -- Skip when assigned to a slice of an unconstrained array (RM 4.3.3(10): the slice supplies the applicable index constraint).
      if Ctx.Enable_Checks and then Len = 0 and then Node_Valid (Arr_T)
        and then not (Is_Slice_Assign_RHS and then Arr_TI.Kind = TK_Unconstrained_Array)
      then
         declare
            Idx_T  : constant Node_Id   := Array_Index_Type (Arr_T, 1);
            Idx_TI : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
         begin
            if Node_Valid (Idx_T) and then Idx_TI.Kind = TK_Scalar then
               declare
                  Bad_Null : constant String := Next_Reg (Ctx.E, "snb");
               begin
                  if Idx_TI.Is_Modular then
                     Emit_Inst (Ctx.E, Bad_Null & " = cmp_eq.i64 " & First_64 & ", 0");
                     Emit_Check_Fail_If (Ctx, Bad_Null, Constraint_Error_Tag (Ctx));
                  elsif Is_Enumeration (Idx_T) then
                     declare
                        Base_Min_U : Unbounded_String;
                        Src_Pir_U  : Unbounded_String := To_Unbounded_String ("i64");
                        BM64       : Unbounded_String;
                     begin
                        if Idx_TI.Has_Enum_Rep then
                           Base_Min_U := To_Unbounded_String
                             (Emit_Enum_Pos_To_Rep (Ctx, Emit_Int_Const (Ctx, 0, "i64", "sb0"), "i64", Idx_T));
                           Src_Pir_U  := Idx_TI.Pir_Type;
                        else
                           Base_Min_U := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "sb0"));
                        end if;
                        BM64 := To_Unbounded_String
                          (Emit_Widen_To_I64 (Ctx, To_String (Base_Min_U), To_String (Src_Pir_U), Idx_TI.Is_Unsigned));
                        Emit_Inst (Ctx.E, Bad_Null & " = cmp_le_s.i64 " & First_64 & ", " & To_String (BM64));
                        Emit_Check_Fail_If (Ctx, Bad_Null, Constraint_Error_Tag (Ctx));
                     end;
                  else
                     declare
                        Bits : constant Natural := Int_Bits_Of_Pir (To_String (Idx_TI.Pir_Type));
                        MinV : Integer_64 := Integer_64'First;
                        MinC : Unbounded_String;
                     begin
                        if Bits = 8 then
                           MinV := -128;
                        elsif Bits = 16 then
                           MinV := -32_768;
                        elsif Bits = 32 then
                           MinV := -2_147_483_648;
                        end if;
                        MinC := To_Unbounded_String (Emit_Int_Const (Ctx, MinV, "i64", "sbm"));
                        Emit_Inst (Ctx.E, Bad_Null & " = cmp_le_s.i64 " & First_64 & ", " & To_String (MinC));
                        Emit_Check_Fail_If (Ctx, Bad_Null, Constraint_Error_Tag (Ctx));
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      -- RM 4.2(10): Per-character component subtype range check for constrained/dynamic character subtypes
      if Ctx.Enable_Checks and then Len > 0 and then Node_Valid (Elem_T)
        and then Elem_TI.Kind = TK_Scalar
        and then Elem_T /= Ctx.Sem.Std.Character_Decl
        and then Elem_T /= Ctx.Sem.Std.Wide_Char_Decl
      then
         declare
            BTy : Unbounded_String;
            Lo  : Unbounded_String;
            Hi  : Unbounded_String;
         begin
            Emit_Type_Bounds (Ctx, Elem_T, BTy, Lo, Hi);
            if Length (Lo) > 0 and then Length (Hi) > 0 then
               declare
                  Elem_Pir : constant String   := Elem_Storage_Pir_Type (Ctx, Elem_TI);
                  Al       : constant Positive := Safe_Align (Elem_Storage_Align (Elem_TI));
                  BT       : constant String   := To_String (BTy);
                  Lp       : constant String   := Next_Label (Ctx.E, "sc_lp");
                  Bd       : constant String   := Next_Label (Ctx.E, "sc_bd");
                  Dn       : constant String   := Next_Label (Ctx.E, "sc_dn");
                  Idx      : constant String   := Next_Reg (Ctx.E, "sci");
                  Cnd      : constant String   := Next_Reg (Ctx.E, "scc");
                  Off      : constant String   := Next_Reg (Ctx.E, "sco");
                  EP       : constant String   := Next_Reg (Ctx.E, "scp");
                  Val      : constant String   := Next_Reg (Ctx.E, "scv");
                  CL       : constant String   := Next_Reg (Ctx.E, "scl");
                  CH       : constant String   := Next_Reg (Ctx.E, "sch");
                  Bad      : constant String   := Next_Reg (Ctx.E, "scb");
                  Nxt      : constant String   := Next_Reg (Ctx.E, "scn");
                  Step     : constant Natural  := Natural'Max (1, Elem_Sz);
               begin
                  Emit_Term (Ctx.E, "jmp " & Lp & "(0)");
                  Emit_Label (Ctx.E, Lp, Idx & ": i64");
                  Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Idx & ", " & Img (Len));
                  Emit_Term (Ctx.E, "br " & Cnd & ", " & Bd & ", " & Dn);
                  Emit_Label (Ctx.E, Bd);
                  if Step = 1 then
                     Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & Ptr_Reg & ", " & Idx);
                  else
                     Emit_Inst (Ctx.E, Off & " = mul.i64 " & Idx & ", " & Img (Step));
                     Emit_Inst (Ctx.E, EP  & " = ptr_add.i64 " & Ptr_Reg & ", " & Off);
                  end if;
                  Emit_Inst (Ctx.E, Val & " = load." & Elem_Pir & " " & EP & ", align " & Img (Al));
                  declare
                     VC : constant String := Emit_Int_Convert (Ctx, Val, Elem_Pir, BT, Elem_TI.Is_Unsigned);
                  begin
                     if Elem_TI.Is_Unsigned then
                        Emit_Inst (Ctx.E, CL & " = cmp_lt_u." & BT & " " & VC & ", " & To_String (Lo));
                        Emit_Inst (Ctx.E, CH & " = cmp_gt_u." & BT & " " & VC & ", " & To_String (Hi));
                     else
                        Emit_Inst (Ctx.E, CL & " = cmp_lt_s." & BT & " " & VC & ", " & To_String (Lo));
                        Emit_Inst (Ctx.E, CH & " = cmp_gt_s." & BT & " " & VC & ", " & To_String (Hi));
                     end if;
                  end;
                  Emit_Inst (Ctx.E, Bad & " = or.i8 " & CL & ", " & CH);
                  Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                  Emit_Inst (Ctx.E, Nxt & " = add.i64 " & Idx & ", 1");
                  Emit_Term (Ctx.E, "jmp " & Lp & "(" & Nxt & ")");
                  Emit_Label (Ctx.E, Dn);
               end;
            end if;
         end;
      end if;

      -- Last = First + Len - 1 (for Len = 0, Last = First - 1 -> empty range)
      declare
         Delta_V : constant Long_Long_Integer := Long_Long_Integer (Len) - 1;
      begin
         if Delta_V = 0 then
            Emit_Inst (Ctx.E, Last_64 & " = add.i64 " & First_64 & ", 0");
         elsif Delta_V > 0 then
            Emit_Inst (Ctx.E, Last_64 & " = add.i64 " & First_64 & ", " & Img (Delta_V));
         else
            Emit_Inst (Ctx.E, Last_64 & " = sub.i64 " & First_64 & ", 1");
         end if;
      end;

      Res.Kind           := EK_Slice;
      Res.Reg            := To_Unbounded_String (Ptr_Reg);
      Res.Pir_Type       := To_Unbounded_String ("ptr");
      Res.Ada_Type       := Arr_T;
      Res.Align          := Safe_Align (Elem_Storage_Align (Elem_TI));
      Res.NDims          := 1;
      Res.First_Regs (1) := To_Unbounded_String (First_64);
      Res.Last_Regs (1)  := To_Unbounded_String (Last_64);
      return Res;
      end;
   end Emit_String_Literal;

   -- =========================================================================
   -- Emit_Array_Aggregate
   -- =========================================================================

   function Emit_Array_Aggregate
     (Ctx         : Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Eff_Type : Node_Id;
      Arr_TI   : Type_Info;
      ND       : Positive := 1;
      Elem_T   : Node_Id;
      Elem_TI  : Type_Info;
      Elem_Sz  : Natural := 1;
      Elem_Al  : Positive := 1;
      Firsts   : Str_Array;
      Lasts    : Str_Array;
      Strides  : Str_Array;
      Base_Ptr : Unbounded_String;
      Tot_E    : Unbounded_String;
      Tot_B    : Unbounded_String;
      Slid_Named   : Boolean := False;
      Dim_Is_Named : array (1 .. Max_Array_Dims) of Boolean := (others => False);

      -- Cache of pre-evaluated choice bounds (RM 4.3.3 / LRM 4.3.2(8): evaluate
      -- all choices across multi-dimensional aggregates once, before values).
      type Cached_Choice is record
         Ch_Node : Node_Id := Nil_Node_Id;
         Lo_Reg  : Unbounded_String;
         Hi_Reg  : Unbounded_String;
      end record;
      Max_Cached_Choices : constant Natural := 256;
      Choice_Cache       : array (1 .. Max_Cached_Choices) of Cached_Choice;
      Num_Cached_Choices : Natural := 0;

      procedure Get_Choice_Bounds_I64
        (Ch    : Node_Id;
         Idx_T : Node_Id;
         CLo   : out Unbounded_String;
         CHi   : out Unbounded_String)
      is
      begin
         for K in 1 .. Num_Cached_Choices loop
            if Choice_Cache (K).Ch_Node = Ch then
               CLo := Choice_Cache (K).Lo_Reg;
               CHi := Choice_Cache (K).Hi_Reg;
               return;
            end if;
         end loop;
         Emit_Choice_Bounds_I64 (Ctx, Ch, Idx_T, CLo, CHi);
      end Get_Choice_Bounds_I64;

      procedure Pre_Eval_Choices (Agg_N : Node_Id; Dim : Positive) is
         AR     : constant Node_Rec   := Get_Node (Agg_N);
         Assocs : constant List_Slice := AR.L1;
         Idx_T  : constant Node_Id    := Array_Index_Type (Eff_Type, Dim);
      begin
         if (AR.Expr_Kind /= A_Positional_Array_Aggregate and then AR.Expr_Kind /= A_Named_Array_Aggregate) then
            return;
         end if;
         for I in 1 .. List_Length (Assocs) loop
            declare
               As_R : constant Node_Rec := Get_Node (List_Item (Assocs, I));
               CLen : constant Natural  := List_Length (As_R.L1);
            begin
               if CLen > 0 then
                  for J in 1 .. CLen loop
                     declare
                        Ch : constant Node_Id := List_Item (As_R.L1, J);
                     begin
                        if Get_Node (Ch).Def_Kind /= An_Others_Choice then
                           declare
                              Already : Boolean := False;
                              CLo, CHi : Unbounded_String;
                           begin
                              for K in 1 .. Num_Cached_Choices loop
                                 if Choice_Cache (K).Ch_Node = Ch then
                                    Already := True;
                                    exit;
                                 end if;
                              end loop;
                              if not Already then
                                 Emit_Choice_Bounds_I64 (Ctx, Ch, Idx_T, CLo, CHi);
                                 if Num_Cached_Choices < Max_Cached_Choices then
                                    Num_Cached_Choices := Num_Cached_Choices + 1;
                                    Choice_Cache (Num_Cached_Choices) :=
                                      (Ch_Node => Ch, Lo_Reg => CLo, Hi_Reg => CHi);
                                 end if;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end if;
               if Dim < ND and then Node_Valid (As_R.C2) then
                  declare
                     VR : constant Node_Rec := Get_Node (As_R.C2);
                  begin
                     if (VR.Expr_Kind = A_Positional_Array_Aggregate or else VR.Expr_Kind = A_Named_Array_Aggregate) then
                        Pre_Eval_Choices (As_R.C2, Dim + 1);
                     end if;
                  end;
               end if;
            end;
         end loop;
      end Pre_Eval_Choices;

      function Agg_Is_Named_No_Others (Agg_N : Node_Id) return Boolean is
         AR       : constant Node_Rec := Get_Node (Agg_N);
         Assocs   : constant List_Slice := AR.L1;
         Has_Ch   : Boolean := False;
         Has_Oth  : Boolean := False;
      begin
         if (AR.Expr_Kind /= A_Positional_Array_Aggregate and then AR.Expr_Kind /= A_Named_Array_Aggregate) then
            return False;
         end if;
         for I in 1 .. List_Length (Assocs) loop
            declare
               As_R : constant Node_Rec := Get_Node (List_Item (Assocs, I));
            begin
               for J in 1 .. List_Length (As_R.L1) loop
                  if Get_Node (List_Item (As_R.L1, J)).Def_Kind = An_Others_Choice then
                     Has_Oth := True;
                  else
                     Has_Ch := True;
                  end if;
               end loop;
            end;
         end loop;
         return Has_Ch and then not Has_Oth;
      end Agg_Is_Named_No_Others;

      function Agg_Positional_Count_No_Others (Agg_N : Node_Id) return Natural is
         AR       : constant Node_Rec := Get_Node (Agg_N);
         Assocs   : constant List_Slice := AR.L1;
         Num_Pos  : Natural := 0;
      begin
         if (AR.Expr_Kind /= A_Positional_Array_Aggregate and then AR.Expr_Kind /= A_Named_Array_Aggregate) then
            return 0;
         end if;
         for I in 1 .. List_Length (Assocs) loop
            declare
               As_R : constant Node_Rec := Get_Node (List_Item (Assocs, I));
            begin
               if List_Length (As_R.L1) = 0 then
                  Num_Pos := Num_Pos + 1;
               else
                  return 0;
               end if;
            end;
         end loop;
         return Num_Pos;
      end Agg_Positional_Count_No_Others;

      -- Infer bounds for dimension D from an aggregate node when Target_Type is unconstrained
      procedure Infer_Dim_Bounds
        (Agg_N : Node_Id;
         Dim   : Positive;
         Lo_64 : out Unbounded_String;
         Hi_64 : out Unbounded_String)
      is
         AR       : constant Node_Rec   := Get_Node (Agg_N);
         Assocs   : constant List_Slice := AR.L1;
         N_Assocs : constant Natural    := List_Length (Assocs);
         Idx_T    : constant Node_Id    := Array_Index_Type (Eff_Type, Dim);
         Num_Pos  : Natural             := 0;
         Has_Ch   : Boolean             := False;
         Has_Oth  : Boolean             := False;
         Min_R    : Unbounded_String;
         Max_R    : Unbounded_String;
         Got_Min  : Boolean             := False;
      begin
         if AR.Expr_Kind = A_String_Literal then
            declare
               Text : constant String := Decode_Ada_String_Lit (Name_Text (AR.Name));
               F64  : constant String := Emit_Index_Subtype_First_I64 (Ctx, Eff_Type, Dim);
               L64  : constant String := Next_Reg (Ctx.E, "agsl");
            begin
               Emit_Inst (Ctx.E, L64 & " = add.i64 " & F64 & ", " & Img (Long_Long_Integer (Text'Length) - 1));
               Lo_64 := To_Unbounded_String (F64);
               Hi_64 := To_Unbounded_String (L64);
               return;
            end;
         end if;

         for I in 1 .. N_Assocs loop
            declare
               As_R : constant Node_Rec := Get_Node (List_Item (Assocs, I));
               CLen : constant Natural  := List_Length (As_R.L1);
            begin
               if CLen = 0 then
                  Num_Pos := Num_Pos + 1;
               else
                  for J in 1 .. CLen loop
                     declare
                        Ch : constant Node_Id := List_Item (As_R.L1, J);
                     begin
                        if Get_Node (Ch).Def_Kind = An_Others_Choice then
                           Has_Oth := True;
                        else
                           Has_Ch := True;
                           declare
                              CLo, CHi : Unbounded_String;
                           begin
                              Get_Choice_Bounds_I64 (Ch, Idx_T, CLo, CHi);
                              if not Got_Min then
                                 Min_R   := CLo;
                                 Max_R   := CHi;
                                 Got_Min := True;
                              else
                                 declare
                                    NMin : constant String := Next_Reg (Ctx.E, "amin");
                                    NMax : constant String := Next_Reg (Ctx.E, "amax");
                                 begin
                                    Emit_Inst (Ctx.E, NMin & " = min_s.i64 " & To_String (Min_R) & ", " & To_String (CLo));
                                    Emit_Inst (Ctx.E, NMax & " = max_s.i64 " & To_String (Max_R) & ", " & To_String (CHi));
                                    Min_R := To_Unbounded_String (NMin);
                                    Max_R := To_Unbounded_String (NMax);
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end if;
            end;
         end loop;

         if Num_Pos > 0 and then not Has_Ch and then not Has_Oth then
            declare
               Idx_Base_Arr : Node_Id := Eff_Type;
               F64          : Unbounded_String;
               L64          : constant String := Next_Reg (Ctx.E, "aghi");
            begin
               if not Node_Valid (Target_Type)
                 and then Node_Valid (Eff_Type)
                 and then Get_Type_Info (Ctx, Root_Type_Decl (Eff_Type)).Kind = TK_Unconstrained_Array
               then
                  Idx_Base_Arr := Root_Type_Decl (Eff_Type);
               end if;
               F64 := To_Unbounded_String (Emit_Index_Subtype_First_I64 (Ctx, Idx_Base_Arr, Dim));
               Emit_Inst (Ctx.E, L64 & " = add.i64 " & To_String (F64) & ", " & Img (Long_Long_Integer (Num_Pos) - 1));
               Lo_64 := F64;
               Hi_64 := To_Unbounded_String (L64);
            end;
         elsif Got_Min and then not Has_Oth then
            Lo_64 := Min_R;
            Hi_64 := Max_R;
         else
            -- Constrained fallback (e.g. (others => ...) must take bounds from Eff_Type)
            declare
               Dummy : Expr_Val;
            begin
               Dummy.Ada_Type := Eff_Type;
               Dummy.NDims    := ND;
               Get_Array_Dim_Bounds (Ctx, Dummy, Dim, Lo_64, Hi_64);
            end;
         end if;
      end Infer_Dim_Bounds;

      -- Populate one element (at Dim = ND) or sub-dimension (at Dim < ND)
      procedure Populate_Slot
        (Val_Node : Node_Id;
         Dim      : Positive;
         Lin_Off  : String);

      procedure Populate_Dim
        (Agg_N    : Node_Id;
         Dim      : Positive;
         Base_Lin : String)
      is
         AR          : constant Node_Rec   := Get_Node (Agg_N);
         Assocs      : constant List_Slice := AR.L1;
         N_Assocs    : constant Natural    := List_Length (Assocs);
         Idx_T       : constant Node_Id    := Array_Index_Type (Eff_Type, Dim);
         First_D     : constant String     := To_String (Firsts (Dim));
         Last_D      : constant String     := To_String (Lasts (Dim));
         Stride_D    : constant String     := To_String (Strides (Dim));
         Others_Expr : Node_Id             := Nil_Node_Id;
         Num_Pos     : Natural             := 0;

         type Choice_Range_Rec is record
            Lo_Reg : Unbounded_String;
            Hi_Reg : Unbounded_String;
         end record;
         Max_Named_Choices : constant Natural := 128;
         Named_Choices     : array (1 .. Max_Named_Choices) of Choice_Range_Rec;
         Num_Named_Choices : Natural := 0;

         function Compute_Sub_Lin (Idx_64 : String) return String is
            Rel : constant String := Next_Reg (Ctx.E, "arel");
            Off : constant String := Next_Reg (Ctx.E, "aoff");
            Res : constant String := Next_Reg (Ctx.E, "alin");
         begin
            Emit_Inst (Ctx.E, Rel & " = sub.i64 " & Idx_64 & ", " & First_D);
            if Dim = ND then
               Emit_Inst (Ctx.E, Res & " = add.i64 " & Base_Lin & ", " & Rel);
            else
               Emit_Inst (Ctx.E, Off & " = mul.i64 " & Rel & ", " & Stride_D);
               Emit_Inst (Ctx.E, Res & " = add.i64 " & Base_Lin & ", " & Off);
            end if;
            return Res;
         end Compute_Sub_Lin;
      begin
         -- Pass 1: Process positional and explicit named associations, recording others => Expr
         for I in 1 .. N_Assocs loop
            declare
               As_N : constant Node_Id  := List_Item (Assocs, I);
               As_R : constant Node_Rec := Get_Node (As_N);
               CLen : constant Natural  := List_Length (As_R.L1);
            begin
               if CLen = 0 then
                  -- Positional item at First_D + Num_Pos
                  declare
                     Pos_Idx : constant String := Next_Reg (Ctx.E, "apos");
                  begin
                     if Ctx.Enable_Checks then
                        declare
                           Dim_Len : constant String := Emit_Dim_Len_I64 (Ctx, First_D, Last_D);
                           Pos_Cnt : constant String := Emit_Int_Const (Ctx, Integer_64 (Num_Pos), "i64", "npos");
                           OOB     : constant String := Next_Reg (Ctx.E, "aoob");
                        begin
                           Emit_Inst (Ctx.E, OOB & " = cmp_ge_u.i64 " & Pos_Cnt & ", " & Dim_Len);
                           Emit_Check_Fail_If (Ctx, OOB, "aggregate positional length check");
                        end;
                     end if;
                     Emit_Inst (Ctx.E, Pos_Idx & " = add.i64 " & First_D & ", " & Img (Num_Pos));
                     declare
                        Sub_Lin : constant String := Compute_Sub_Lin (Pos_Idx);
                     begin
                        Populate_Slot (As_R.C2, Dim, Sub_Lin);
                     end;
                     Num_Pos := Num_Pos + 1;
                  end;
               else
                  for J in 1 .. CLen loop
                     declare
                        Ch : constant Node_Id := List_Item (As_R.L1, J);
                     begin
                        if Get_Node (Ch).Def_Kind = An_Others_Choice then
                           Others_Expr := As_R.C2;
                        elsif Is_Choice_Range_Node (Ch) then
                           declare
                              CLo, CHi : Unbounded_String;
                              IV_Slot  : constant String := Next_Reg (Ctx.E, "aiv");
                              Hdr_Lbl  : constant String := Next_Label (Ctx.E, "agr_hdr");
                              Bdy_Lbl  : constant String := Next_Label (Ctx.E, "agr_bdy");
                              End_Lbl  : constant String := Next_Label (Ctx.E, "agr_end");
                              Cur_K    : constant String := Next_Reg (Ctx.E, "ack");
                              Cond     : constant String := Next_Reg (Ctx.E, "acnd");
                              Cur_I    : constant String := Next_Reg (Ctx.E, "aci");
                              Nxt_K    : constant String := Next_Reg (Ctx.E, "ank");
                           begin
                              Get_Choice_Bounds_I64 (Ch, Idx_T, CLo, CHi);
                              if Num_Named_Choices < Max_Named_Choices then
                                 Num_Named_Choices := Num_Named_Choices + 1;
                                 Named_Choices (Num_Named_Choices) := (Lo_Reg => CLo, Hi_Reg => CHi);
                              end if;

                              if Ctx.Enable_Checks then
                                 declare
                                    NN   : constant String := Next_Reg (Ctx.E, "acnn");
                                    BLo  : constant String := Next_Reg (Ctx.E, "aclo");
                                    BHi  : constant String := Next_Reg (Ctx.E, "achi");
                                    BAny : constant String := Next_Reg (Ctx.E, "acbd");
                                    Fail : constant String := Next_Reg (Ctx.E, "acfl");
                                 begin
                                    Emit_Inst (Ctx.E, NN & " = cmp_le_s.i64 " & To_String (CLo) & ", " & To_String (CHi));
                                    Emit_Inst (Ctx.E, BLo & " = cmp_lt_s.i64 " & To_String (CLo) & ", " & First_D);
                                    Emit_Inst (Ctx.E, BHi & " = cmp_gt_s.i64 " & To_String (CHi) & ", " & Last_D);
                                    Emit_Inst (Ctx.E, BAny & " = or.i8 " & BLo & ", " & BHi);
                                    Emit_Inst (Ctx.E, Fail & " = and.i8 " & NN & ", " & BAny);
                                    Emit_Check_Fail_If (Ctx, Fail, "aggregate range choice bounds");
                                 end;
                              end if;

                              -- Overflow-safe counted loop (handles CHi = INT64_MAX without wraparound)
                              declare
                                 Ch_Len : constant String := Emit_Dim_Len_I64 (Ctx, To_String (CLo), To_String (CHi));
                              begin
                                 Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                                 Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                                 Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

                                 Emit_Label (Ctx.E, Hdr_Lbl);
                                 Emit_Inst (Ctx.E, Cur_K & " = load.i64 " & IV_Slot & ", align 8");
                                 Emit_Inst (Ctx.E, Cond & " = cmp_lt_u.i64 " & Cur_K & ", " & Ch_Len);
                                 Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_Lbl & ", " & End_Lbl);

                                 Emit_Label (Ctx.E, Bdy_Lbl);
                                 Emit_Inst (Ctx.E, Cur_I & " = add.i64 " & To_String (CLo) & ", " & Cur_K);
                                 declare
                                    Sub_Lin : constant String := Compute_Sub_Lin (Cur_I);
                                 begin
                                    Populate_Slot (As_R.C2, Dim, Sub_Lin);
                                 end;
                                 Emit_Inst (Ctx.E, Nxt_K & " = add.i64 " & Cur_K & ", 1");
                                 Emit_Inst (Ctx.E, "store.i64 " & Nxt_K & ", " & IV_Slot & ", align 8");
                                 Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

                                 Emit_Label (Ctx.E, End_Lbl);
                              end;
                           end;
                        else
                           -- Single named choice
                           declare
                              CLo, CHi : Unbounded_String;
                           begin
                              Get_Choice_Bounds_I64 (Ch, Idx_T, CLo, CHi);
                              if Num_Named_Choices < Max_Named_Choices then
                                 Num_Named_Choices := Num_Named_Choices + 1;
                                 Named_Choices (Num_Named_Choices) := (Lo_Reg => CLo, Hi_Reg => CHi);
                              end if;
                              if Ctx.Enable_Checks then
                                 declare
                                    BLo  : constant String := Next_Reg (Ctx.E, "aclo");
                                    BHi  : constant String := Next_Reg (Ctx.E, "achi");
                                    Fail : constant String := Next_Reg (Ctx.E, "acfl");
                                 begin
                                    Emit_Inst (Ctx.E, BLo & " = cmp_lt_s.i64 " & To_String (CLo) & ", " & First_D);
                                    Emit_Inst (Ctx.E, BHi & " = cmp_gt_s.i64 " & To_String (CLo) & ", " & Last_D);
                                    Emit_Inst (Ctx.E, Fail & " = or.i8 " & BLo & ", " & BHi);
                                    Emit_Check_Fail_If (Ctx, Fail, "aggregate choice bounds");
                                 end;
                              end if;
                              declare
                                 Sub_Lin : constant String := Compute_Sub_Lin (To_String (CLo));
                              begin
                                 Populate_Slot (As_R.C2, Dim, Sub_Lin);
                              end;
                           end;
                        end if;
                     end;
                  end loop;
               end if;
            end;
         end loop;

         -- If positional-only without others, check exact length (catches BOTH too short AND too long!)
         if not Node_Valid (Others_Expr)
           and then Num_Pos > 0
           and then Num_Named_Choices = 0
           and then Ctx.Enable_Checks
         then
            declare
               Dim_Len : constant String := Emit_Dim_Len_I64 (Ctx, First_D, Last_D);
               Pos_Cnt : constant String := Emit_Int_Const (Ctx, Integer_64 (Num_Pos), "i64", "npos");
               Bad_Len : constant String := Next_Reg (Ctx.E, "aplen");
            begin
               Emit_Inst (Ctx.E, Bad_Len & " = cmp_ne.i64 " & Pos_Cnt & ", " & Dim_Len);
               Emit_Check_Fail_If (Ctx, Bad_Len, Constraint_Error_Tag (Ctx));
            end;
         end if;

         -- Pass 2: Populate remaining uncovered slots with others => Expr
         -- Overflow-safe counted loop (handles Last_D = INT64_MAX without wraparound)
         if Node_Valid (Others_Expr) then
            declare
               Dim_Len : constant String := Emit_Dim_Len_I64 (Ctx, First_D, Last_D);
               Start_K : constant String := Emit_Int_Const (Ctx, Integer_64 (Num_Pos), "i64", "aost");
               IV_Slot : constant String := Next_Reg (Ctx.E, "aoiv");
               Hdr_Lbl : constant String := Next_Label (Ctx.E, "ago_hdr");
               Bdy_Lbl : constant String := Next_Label (Ctx.E, "ago_bdy");
               Nxt_Lbl : constant String := Next_Label (Ctx.E, "ago_nxt");
               End_Lbl : constant String := Next_Label (Ctx.E, "ago_end");
               Cur_K   : constant String := Next_Reg (Ctx.E, "aok");
               Cond    : constant String := Next_Reg (Ctx.E, "aocnd");
               Cur_I   : constant String := Next_Reg (Ctx.E, "aoi");
               Nxt_K   : constant String := Next_Reg (Ctx.E, "aonk");
            begin
               Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
               Emit_Inst (Ctx.E, "store.i64 " & Start_K & ", " & IV_Slot & ", align 8");
               Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

               Emit_Label (Ctx.E, Hdr_Lbl);
               Emit_Inst (Ctx.E, Cur_K & " = load.i64 " & IV_Slot & ", align 8");
               Emit_Inst (Ctx.E, Cond & " = cmp_lt_u.i64 " & Cur_K & ", " & Dim_Len);
               Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_Lbl & ", " & End_Lbl);

               Emit_Label (Ctx.E, Bdy_Lbl);
               Emit_Inst (Ctx.E, Cur_I & " = add.i64 " & First_D & ", " & Cur_K);
               if Num_Named_Choices > 0 then
                  declare
                     Covered : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "cov"));
                     Fill_L  : constant String := Next_Label (Ctx.E, "ago_fill");
                  begin
                     for K in 1 .. Num_Named_Choices loop
                        declare
                           Ge_Lo : constant String := Next_Reg (Ctx.E, "cge");
                           Le_Hi : constant String := Next_Reg (Ctx.E, "cle");
                           Hit   : constant String := Next_Reg (Ctx.E, "chit");
                           NCov  : constant String := Next_Reg (Ctx.E, "cov");
                        begin
                           Emit_Inst (Ctx.E, Ge_Lo & " = cmp_ge_s.i64 " & Cur_I & ", " & To_String (Named_Choices (K).Lo_Reg));
                           Emit_Inst (Ctx.E, Le_Hi & " = cmp_le_s.i64 " & Cur_I & ", " & To_String (Named_Choices (K).Hi_Reg));
                           Emit_Inst (Ctx.E, Hit & " = and.i8 " & Ge_Lo & ", " & Le_Hi);
                           Emit_Inst (Ctx.E, NCov & " = or.i8 " & To_String (Covered) & ", " & Hit);
                           Covered := To_Unbounded_String (NCov);
                        end;
                     end loop;
                     Emit_Term (Ctx.E, "br " & To_String (Covered) & ", " & Nxt_Lbl & ", " & Fill_L);
                     Emit_Label (Ctx.E, Fill_L);
                  end;
               end if;

               declare
                  Sub_Lin : constant String := Compute_Sub_Lin (Cur_I);
               begin
                  Populate_Slot (Others_Expr, Dim, Sub_Lin);
               end;
               Emit_Term (Ctx.E, "jmp " & Nxt_Lbl);

               Emit_Label (Ctx.E, Nxt_Lbl);
               Emit_Inst (Ctx.E, Nxt_K & " = add.i64 " & Cur_K & ", 1");
               Emit_Inst (Ctx.E, "store.i64 " & Nxt_K & ", " & IV_Slot & ", align 8");
               Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

               Emit_Label (Ctx.E, End_Lbl);
            end;
         end if;
      end Populate_Dim;

      procedure Populate_Slot
        (Val_Node : Node_Id;
         Dim      : Positive;
         Lin_Off  : String)
      is
         VR : constant Node_Rec := Get_Node (Val_Node);
      begin
         if Dim < ND then
            if (VR.Expr_Kind = A_Positional_Array_Aggregate or else VR.Expr_Kind = A_Named_Array_Aggregate) then
               -- RM 4.3.3(27): Sub-aggregate bounds must match the inner dimension's bounds!
               if Ctx.Enable_Checks then
                  declare
                     Is_Named_Sub : constant Boolean := Agg_Is_Named_No_Others (Val_Node);
                     Pos_Sub_Cnt  : constant Natural := Agg_Positional_Count_No_Others (Val_Node);
                  begin
                     if Is_Named_Sub then
                        declare
                           Sub_Lo, Sub_Hi : Unbounded_String;
                           Ne_Lo : constant String := Next_Reg (Ctx.E, "sbnl");
                           Ne_Hi : constant String := Next_Reg (Ctx.E, "sbnh");
                           Bad   : constant String := Next_Reg (Ctx.E, "sbbd");
                        begin
                           Infer_Dim_Bounds (Val_Node, Dim + 1, Sub_Lo, Sub_Hi);
                           Emit_Inst (Ctx.E, Ne_Lo & " = cmp_ne.i64 " & To_String (Sub_Lo) & ", " & To_String (Firsts (Dim + 1)));
                           Emit_Inst (Ctx.E, Ne_Hi & " = cmp_ne.i64 " & To_String (Sub_Hi) & ", " & To_String (Lasts (Dim + 1)));
                           Emit_Inst (Ctx.E, Bad   & " = or.i8 " & Ne_Lo & ", " & Ne_Hi);
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     elsif Pos_Sub_Cnt > 0 and then Dim_Is_Named (Dim + 1) then
                        declare
                           Sub_Lo, Sub_Hi : Unbounded_String;
                           Ne_Lo : constant String := Next_Reg (Ctx.E, "spnl");
                           Ne_Hi : constant String := Next_Reg (Ctx.E, "spnh");
                           Bad   : constant String := Next_Reg (Ctx.E, "spbd");
                        begin
                           Infer_Dim_Bounds (Val_Node, Dim + 1, Sub_Lo, Sub_Hi);
                           Emit_Inst (Ctx.E, Ne_Lo & " = cmp_ne.i64 " & To_String (Sub_Lo) & ", " & To_String (Firsts (Dim + 1)));
                           Emit_Inst (Ctx.E, Ne_Hi & " = cmp_ne.i64 " & To_String (Sub_Hi) & ", " & To_String (Lasts (Dim + 1)));
                           Emit_Inst (Ctx.E, Bad   & " = or.i8 " & Ne_Lo & ", " & Ne_Hi);
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     end if;
                  end;
               end if;
               Populate_Dim (Val_Node, Dim + 1, Lin_Off);
            elsif VR.Expr_Kind = A_String_Literal and then Dim + 1 = ND then
               declare
                  SV      : constant Expr_Val := Emit_String_Literal (Ctx, Val_Node, Eff_Type);
                  Row_Len : constant String   := Emit_Dim_Len_I64 (Ctx, To_String (Firsts (ND)), To_String (Lasts (ND)));
                  S_Len   : constant String   := Emit_Dim_Len_I64 (Ctx, To_String (SV.First_Regs (1)), To_String (SV.Last_Regs (1)));
                  Bytes   : constant String   := Next_Reg (Ctx.E, "srb");
                  Dst_P   : constant String   := Emit_Arr_Elem_Ptr (Ctx, Arr_TI, Elem_TI, To_String (Base_Ptr), Lin_Off);
               begin
                  if Ctx.Enable_Checks then
                     declare
                        Neq : constant String := Next_Reg (Ctx.E, "srne");
                     begin
                        Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & Row_Len & ", " & S_Len);
                        Emit_Check_Fail_If (Ctx, Neq, "sub-aggregate string length mismatch");
                     end;
                  end if;
                  Emit_Inst (Ctx.E, Bytes & " = mul.i64 " & Row_Len & ", " & Img (Elem_Sz));
                  Emit_Guarded_Memcpy (Ctx, Dst_P, To_String (SV.Reg), Bytes, Elem_Al);
               end;
            else
               -- Arbitrary sub-array expression
               declare
                  Sub_V : constant Expr_Val := Emit_Expr (Ctx, Val_Node);
                  Bytes : constant String   := Next_Reg (Ctx.E, "subb");
                  Dst_P : constant String   := Emit_Arr_Elem_Ptr (Ctx, Arr_TI, Elem_TI, To_String (Base_Ptr), Lin_Off);
               begin
                  Emit_Inst (Ctx.E, Bytes & " = mul.i64 " & To_String (Strides (Dim)) & ", " & Img (Elem_Sz));
                  Emit_Guarded_Memcpy (Ctx, Dst_P, To_String (Sub_V.Reg), Bytes, Elem_Al);
               end;
            end if;
         else
            -- Leaf element at Dim = ND
            declare
               V : constant Expr_Val := Emit_Expr (Ctx, Val_Node, Elem_T);
            begin
               if Arr_TI.Is_Bit_Packed then
                  declare
                     Bit_I8 : Unbounded_String := V.Reg;
                  begin
                     if To_String (V.Pir_Type) /= "i8" then
                        Bit_I8 := To_Unbounded_String
                          (Emit_Int_Convert (Ctx, To_String (V.Reg), To_String (V.Pir_Type), "i8", True));
                     end if;
                     Emit_Write_Bit (Ctx, To_String (Base_Ptr), Lin_Off, To_String (Bit_I8));
                  end;
               else
                  declare
                     Slot_P : constant String := Emit_Arr_Elem_Ptr (Ctx, Arr_TI, Elem_TI, To_String (Base_Ptr), Lin_Off);
                  begin
                     if Elem_TI.Kind = TK_Scalar then
                        Emit_Store_Scalar_To_Ptr (Ctx, Slot_P, V, Elem_T, Elem_TI);
                     else
                        A95_CG_Expr.Composite.Emit_Copy_Composite (Ctx, Slot_P, V, Elem_T, Is_Assign => False);
                     end if;
                  end;
               end if;
            end;
         end if;
      end Populate_Slot;

      Res : Expr_Val;
   begin
      if Node_Valid (Target_Type)
        and then (Is_Array (Target_Type)
                  or else (Get_Node (Target_Type).Elem_Kind = A_Definition
                           and then Get_Node (Target_Type).Def_Kind = A_Subtype_Indication))
      then
         Eff_Type := Target_Type;
      elsif Node_Valid (Rec.Sem_Type) then
         Eff_Type := Rec.Sem_Type;
      else
         Eff_Type := Target_Type;
      end if;
      Arr_TI := Get_Type_Info (Ctx, Eff_Type);
      if Arr_TI.NDims > 0 then
         ND := Arr_TI.NDims;
      elsif Node_Valid (Eff_Type) and then Array_Dimensions (Eff_Type) > 0 then
         ND := Array_Dimensions (Eff_Type);
      else
         ND := 1;
      end if;
      if Node_Valid (Arr_TI.Elem_Type)
        and then Get_Node (Arr_TI.Elem_Type).Elem_Kind = A_Definition
        and then Get_Node (Arr_TI.Elem_Type).Def_Kind = A_Subtype_Indication
        and then Node_Valid (Get_Node (Arr_TI.Elem_Type).C2)
      then
         Elem_T := Arr_TI.Elem_Type;
      else
         Elem_T := Array_Component_Type (Eff_Type);
      end if;
      Elem_TI := Get_Type_Info (Ctx, Elem_T);
      if Arr_TI.Comp_Stride > 0 then
         Elem_Sz := Arr_TI.Comp_Stride;
      else
         Elem_Sz := Elem_Storage_Size (Elem_TI);
      end if;
      Elem_Al := Safe_Align (Elem_Storage_Align (Elem_TI));

      -- Step 0: Pre-evaluate all choices once across all dimensions before any values (RM 4.3.3)
      Pre_Eval_Choices (Node, 1);

      -- Step 1: Determine bounds for every dimension 1 .. ND
      declare
         Cur_Agg : Node_Id := Node;
      begin
         for D in 1 .. ND loop
            declare
               Pos_Cnt      : Natural := 0;
               Pos_Mismatch : Boolean := False;
            begin
               if Node_Valid (Cur_Agg) then
                  Pos_Cnt := Agg_Positional_Count_No_Others (Cur_Agg);
               end if;
               if Pos_Cnt > 0 and then Arr_TI.Kind = TK_Constrained_Array and then D <= Arr_TI.NDims then
                  if not Node_Valid (Target_Type) then
                     -- RM 4.3.3(10, 24): No applicable index constraint (e.g. operand of =, /=, in):
                     -- positional aggregate takes its own bounds from index subtype's First + Pos_Cnt - 1!
                     Pos_Mismatch := True;
                  elsif Arr_TI.Dims (D).Is_Static then
                     declare
                        Tgt_Len : Integer_64 := 0;
                     begin
                        if Arr_TI.Dims (D).Last >= Arr_TI.Dims (D).First then
                           Tgt_Len := Arr_TI.Dims (D).Last - Arr_TI.Dims (D).First + 1;
                        end if;
                        Pos_Mismatch := (Integer_64 (Pos_Cnt) /= Tgt_Len);
                     end;
                  end if;
               end if;

               if Node_Valid (Cur_Agg)
                 and then (Agg_Is_Named_No_Others (Cur_Agg) or else Pos_Mismatch)
               then
                  -- RM 4.3.3(24,28): Named or positional aggregate without others has its own
                  -- bounds (so slice assignments like B13(0..4) := (T,F,T,T,F) and sliding work!)
                  if Agg_Is_Named_No_Others (Cur_Agg) then
                     Dim_Is_Named (D) := True;
                  end if;
                  Infer_Dim_Bounds (Cur_Agg, D, Firsts (D), Lasts (D));
                  Slid_Named := True;
               elsif Pos_Cnt > 0
                 and then Arr_TI.Kind = TK_Constrained_Array
                 and then D <= Arr_TI.NDims
                 and then not Arr_TI.Dims (D).Is_Static
               then
                  -- RM 4.3.3(24): Positional aggregate with dynamic constrained target takes lower
                  -- bound from target subtype and upper bound = First + Pos_Cnt - 1!
                  declare
                     Dummy   : Expr_Val;
                     Ign_Hi  : Unbounded_String;
                     Pos_Hi  : constant String := Next_Reg (Ctx.E, "apdyn");
                  begin
                     Dummy.Ada_Type := Eff_Type;
                     Dummy.NDims    := ND;
                     Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Ign_Hi);
                     Emit_Inst (Ctx.E, Pos_Hi & " = add.i64 " & To_String (Firsts (D)) & ", " & Img (Long_Long_Integer (Pos_Cnt) - 1));
                     Lasts (D) := To_Unbounded_String (Pos_Hi);
                  end;
               elsif Arr_TI.Kind = TK_Constrained_Array and then D <= Arr_TI.NDims then
                  declare
                     Dummy : Expr_Val;
                  begin
                     Dummy.Ada_Type := Eff_Type;
                     Dummy.NDims    := ND;
                     Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                  end;
               elsif Node_Valid (Cur_Agg) then
                  Infer_Dim_Bounds (Cur_Agg, D, Firsts (D), Lasts (D));
               else
                  declare
                     Dummy : Expr_Val;
                  begin
                     Dummy.Ada_Type := Eff_Type;
                     Dummy.NDims    := ND;
                     Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                  end;
               end if;
            end;

            -- Descend into first sub-aggregate to infer inner dimension bounds if needed
            if D < ND and then Node_Valid (Cur_Agg) then
               declare
                  CAR : constant Node_Rec := Get_Node (Cur_Agg);
               begin
                  if (CAR.Expr_Kind = A_Positional_Array_Aggregate or else CAR.Expr_Kind = A_Named_Array_Aggregate)
                    and then List_Length (CAR.L1) > 0
                  then
                     Cur_Agg := Get_Node (List_Item (CAR.L1, 1)).C2;
                  else
                     Cur_Agg := Nil_Node_Id;
                  end if;
               end;
            end if;
         end loop;
      end;

      -- RM 4.3.3(28): For EVERY non-null dimension D of an array aggregate (independently,
      -- even if another dimension is null!), both Firsts(D) and Lasts(D) must belong to
      -- the index subtype of the base array type!
      if Ctx.Enable_Checks and then Node_Valid (Eff_Type) then
         declare
            Root_A  : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Eff_Type));
            Idx_Src : Node_Id := Eff_Type;
         begin
            if Node_Valid (Root_A) then
               Idx_Src := Root_A;
            end if;
            for D in 1 .. ND loop
               declare
                  Idx_T : constant Node_Id := Array_Index_Type (Idx_Src, D);
               begin
                  if Node_Valid (Idx_T) then
                     declare
                        IPir, ILo, IHi : Unbounded_String;
                        ITI     : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
                        Idx_Lo  : Unbounded_String;
                        Idx_Hi  : Unbounded_String;
                        Use_Uns : Boolean := False;
                     begin
                        Emit_Type_Bounds (Ctx, Idx_T, IPir, ILo, IHi);
                        if Length (ILo) > 0 and then Length (IHi) > 0 then
                           if ITI.Has_Enum_Rep then
                              ILo := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (ILo), To_String (IPir), Idx_T));
                              IHi := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (IHi), To_String (IPir), Idx_T));
                              Idx_Lo := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (ILo), To_String (IPir), False));
                              Idx_Hi := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (IHi), To_String (IPir), False));
                           else
                              Idx_Lo := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (ILo), To_String (IPir), ITI.Is_Unsigned));
                              Idx_Hi := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (IHi), To_String (IPir), ITI.Is_Unsigned));
                              Use_Uns := ITI.Is_Unsigned and then Int_Bits_Of_Pir (To_String (ITI.Pir_Type)) = 64;
                           end if;
                           declare
                              Sfx    : constant String := A95_Containers.Sel_Str (Use_Uns, "_u.i64 ", "_s.i64 ");
                              NonNul : constant String := Next_Reg (Ctx.E, "adnn");
                              LoBad  : constant String := Next_Reg (Ctx.E, "adlb");
                              HiBad  : constant String := Next_Reg (Ctx.E, "adhb");
                              OrBad  : constant String := Next_Reg (Ctx.E, "adob");
                              Fail   : constant String := Next_Reg (Ctx.E, "adfl");
                           begin
                              Emit_Inst (Ctx.E, NonNul & " = cmp_le" & Sfx & To_String (Firsts (D)) & ", " & To_String (Lasts (D)));
                              Emit_Inst (Ctx.E, LoBad  & " = cmp_lt" & Sfx & To_String (Firsts (D)) & ", " & To_String (Idx_Lo));
                              Emit_Inst (Ctx.E, HiBad  & " = cmp_gt" & Sfx & To_String (Lasts (D)) & ", " & To_String (Idx_Hi));
                              Emit_Inst (Ctx.E, OrBad  & " = or.i8 " & LoBad & ", " & HiBad);
                              Emit_Inst (Ctx.E, Fail   & " = and.i8 " & NonNul & ", " & OrBad);
                              Emit_Check_Fail_If (Ctx, Fail, Constraint_Error_Tag (Ctx));
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;

      -- Step 2: Compute row-major strides for dimensions 1 .. ND
      Strides (ND) := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "strd"));
      for D in reverse 1 .. ND - 1 loop
         declare
            Next_Len : constant String :=
              Emit_Dim_Len_I64
                (Ctx, To_String (Firsts (D + 1)), To_String (Lasts (D + 1)),
                 Is_Dim_Unsigned_64 (Ctx, Target_Type, D + 1));
            S_Reg    : constant String := Next_Reg (Ctx.E, "strd");
         begin
            if D + 1 = ND then
               Strides (D) := To_Unbounded_String (Next_Len);
            else
               Emit_Inst (Ctx.E, S_Reg & " = mul.i64 " & Next_Len & ", " & To_String (Strides (D + 1)));
               Strides (D) := To_Unbounded_String (S_Reg);
            end if;
         end;
      end loop;

      -- Step 3: Allocate storage (stack for statically-sized constrained arrays, secondary stack otherwise)
      Emit_Array_Byte_Size
        (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B,
         Is_Unsigned_64 => Arr_Dim_Unsigned_Flags (Ctx, Target_Type),
         Is_Bit_Packed  => Arr_TI.Is_Bit_Packed);

      if not Slid_Named
        and then Arr_TI.Kind = TK_Constrained_Array
        and then not Arr_TI.Is_Dynamic
        and then Arr_TI.Byte_Size > 0
        and then Arr_TI.Byte_Size <= 65536
      then
         declare
            P  : constant String   := Next_Reg (Ctx.E, "aagg");
            Al : constant Positive := Safe_Align (Arr_TI.Align);
         begin
            Emit_Entry_Alloca (Ctx.E, P & " = alloca.ptr " & Img (Arr_TI.Byte_Size) & ", align " & Img (Al));
            Base_Ptr := To_Unbounded_String (P);
            if Arr_TI.Is_Bit_Packed then
               Emit_Inst (Ctx.E, "memset " & P & ", 0, " & Img (Arr_TI.Byte_Size) & ", align " & Img (Al));
            end if;
         end;
      else
         declare
            Al       : Positive := Elem_Al;
            Alloc_Sz : constant String := Next_Reg (Ctx.E, "aasz");
            SS_Ptr   : Unbounded_String;
         begin
            if Arr_TI.Is_Bit_Packed then
               Al := 1;
            end if;
            Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
            Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_Sz & ", " & Img (Al), "ptr", SS_Ptr);
            Base_Ptr := SS_Ptr;
            if Arr_TI.Is_Bit_Packed then
               Emit_Guarded_Memset_Zero (Ctx, To_String (Base_Ptr), To_String (Tot_B), 1);
            end if;
         end;
      end if;

      -- Step 4: Populate all dimensions starting at linear offset 0
      declare
         Zero_Lin : constant String := Emit_Int_Const (Ctx, 0, "i64", "lin0");
      begin
         Populate_Dim (Node, 1, Zero_Lin);
      end;

      -- Step 5: Build return Expr_Val
      if not Slid_Named and then Arr_TI.Kind = TK_Constrained_Array and then not Arr_TI.Is_Dynamic then
         Res.Kind := EK_Addr;
      else
         Res.Kind := EK_Slice;
      end if;
      Res.Reg        := Base_Ptr;
      Res.Pir_Type   := To_Unbounded_String ("ptr");
      Res.Ada_Type   := Eff_Type;
      if Arr_TI.Is_Bit_Packed then
         Res.Align := 1;
      else
         Res.Align := Elem_Al;
      end if;
      Res.NDims      := ND;
      Res.First_Regs := Firsts;
      Res.Last_Regs  := Lasts;
      return Res;
   end Emit_Array_Aggregate;

   -- =========================================================================
   -- Emit_Array_Concat
   -- =========================================================================

   function Emit_Array_Concat
     (Ctx      : Context;
      Left     : Node_Id;
      Right    : Node_Id;
      Res_Type : Node_Id) return Expr_Val
   is
      L_Type  : constant Node_Id := Get_Node (Left).Sem_Type;
      R_Type  : constant Node_Id := Get_Node (Right).Sem_Type;
      Eff_T   : Node_Id;
      Res_TI  : Type_Info;
      Elem_T  : Node_Id;
      Elem_TI : Type_Info;
      Elem_Sz : Natural;
      Elem_Al : Positive;

      function Operand_Is_Array (Op_T : Node_Id) return Boolean is
      begin
         if not Node_Valid (Op_T) or else not Is_Array (Op_T) then
            return False;
         end if;
         if not Is_Array (Elem_T) then
            return True;
         end if;
         return Full_Type_Decl (Base_Type_Decl (Op_T)) = Full_Type_Decl (Base_Type_Decl (Eff_T));
      end Operand_Is_Array;

      Raw_Base_T : Node_Id;
      Root_Arr_T : Node_Id;
      Op_Base_T  : Node_Id;
      L_Is_Arr   : Boolean;
      R_Is_Arr   : Boolean;
      L_Hint     : Node_Id;
      R_Hint     : Node_Id;
      LV         : Expr_Val;
      RV         : Expr_Val;

      L_Lo, L_Hi : Unbounded_String;
      R_Lo, R_Hi : Unbounded_String;
      L_Len      : Unbounded_String;
      R_Len      : Unbounded_String;
      L_Non_Emp  : Unbounded_String;
      Tot_Len    : constant String := Next_Reg (Ctx.E, "clen");
      Tot_Bytes  : constant String := Next_Reg (Ctx.E, "cbyt");
      Alloc_Sz   : constant String := Next_Reg (Ctx.E, "casz");
      Res_Ptr    : Unbounded_String;
      Res_First  : Unbounded_String;
      Res_Last_0 : constant String := Next_Reg (Ctx.E, "clst0");
      Res_Last   : Unbounded_String;
      Sum_FL     : constant String := Next_Reg (Ctx.E, "cfl");
      Res        : Expr_Val;
   begin
      if Node_Valid (Res_Type) and then Is_Array (Res_Type) then
         Eff_T := Res_Type;
      elsif Node_Valid (L_Type) and then Is_Array (L_Type) then
         Eff_T := L_Type;
      elsif Node_Valid (R_Type) and then Is_Array (R_Type) then
         Eff_T := R_Type;
      else
         Eff_T := Res_Type;
      end if;
      Res_TI := Get_Type_Info (Ctx, Eff_T);
      if Node_Valid (Res_TI.Elem_Type)
        and then Get_Node (Res_TI.Elem_Type).Elem_Kind = A_Definition
        and then Get_Node (Res_TI.Elem_Type).Def_Kind = A_Subtype_Indication
        and then Node_Valid (Get_Node (Res_TI.Elem_Type).C2)
      then
         Elem_T := Res_TI.Elem_Type;
      else
         Elem_T := Array_Component_Type (Eff_T);
      end if;
      Elem_TI := Get_Type_Info (Ctx, Elem_T);
      Elem_Sz := Elem_Storage_Size (Elem_TI);
      Elem_Al := Safe_Align (Elem_Storage_Align (Elem_TI));

      -- Determine the unconstrained base array type (for derived constrained subtypes like
      -- `type T is new Parent (5 .. 7);`, T'Base is unconstrained with Parent's index subtype!).
      Raw_Base_T := Full_Type_Decl (Base_Type_Decl (Eff_T));
      Root_Arr_T := Full_Type_Decl (Root_Type_Decl (Eff_T));
      if Node_Valid (Root_Arr_T)
        and then Get_Type_Info (Ctx, Root_Arr_T).Kind = TK_Unconstrained_Array
      then
         Op_Base_T := Root_Arr_T;
      elsif Node_Valid (Raw_Base_T) then
         Op_Base_T := Raw_Base_T;
      else
         Op_Base_T := Eff_T;
      end if;

      L_Is_Arr := Operand_Is_Array (L_Type);
      R_Is_Arr := Operand_Is_Array (R_Type);
      if L_Is_Arr then
         L_Hint := Op_Base_T;
      else
         L_Hint := Elem_T;
      end if;
      if R_Is_Arr then
         R_Hint := Op_Base_T;
      else
         R_Hint := Elem_T;
      end if;
      LV := Emit_Expr (Ctx, Left, L_Hint);
      RV := Emit_Expr (Ctx, Right, R_Hint);

      if L_Is_Arr then
         Get_Array_Dim_Bounds (Ctx, LV, 1, L_Lo, L_Hi);
         L_Len := To_Unbounded_String
           (Emit_Dim_Len_I64 (Ctx, To_String (L_Lo), To_String (L_Hi), Is_Dim_Unsigned_64 (Ctx, LV.Ada_Type, 1)));
      else
         L_Len := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "llen"));
      end if;

      if R_Is_Arr then
         Get_Array_Dim_Bounds (Ctx, RV, 1, R_Lo, R_Hi);
         R_Len := To_Unbounded_String
           (Emit_Dim_Len_I64 (Ctx, To_String (R_Lo), To_String (R_Hi), Is_Dim_Unsigned_64 (Ctx, RV.Ada_Type, 1)));
      else
         R_Len := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "rlen"));
      end if;

      -- Result lower bound (RM 4.5.3(5-6)):
      -- If Left is a null array and Right is an array, result is Right (both First AND Last!);
      -- otherwise, for a constrained array type lower bound is Op_Base_T'First,
      -- and for an unconstrained array type it is Left'First (or Index_Subtype'First if Left is scalar).
      if L_Is_Arr then
         declare
            Op_Base_Con : constant Boolean :=
              Node_Valid (Op_Base_T)
              and then Get_Type_Info (Ctx, Op_Base_T).Kind = TK_Constrained_Array;
            L_Non_Empty : constant String := Next_Reg (Ctx.E, "clne");
            Non_Emp_Lo  : Unbounded_String;
            Fallback_Lo : Unbounded_String;
            F_Reg       : constant String := Next_Reg (Ctx.E, "cfst");
         begin
            if Op_Base_Con then
               Non_Emp_Lo := To_Unbounded_String (Emit_Index_Subtype_First_I64 (Ctx, Op_Base_T, 1));
            else
               Non_Emp_Lo := L_Lo;
            end if;
            if R_Is_Arr then
               Fallback_Lo := R_Lo;
            else
               Fallback_Lo := To_Unbounded_String (Emit_Index_Subtype_First_I64 (Ctx, Op_Base_T, 1));
            end if;
            Emit_Inst (Ctx.E, L_Non_Empty & " = cmp_gt_s.i64 " & To_String (L_Len) & ", 0");
            Emit_Inst (Ctx.E, F_Reg & " = select.i64 " & L_Non_Empty & ", " & To_String (Non_Emp_Lo) & ", " & To_String (Fallback_Lo));
            L_Non_Emp := To_Unbounded_String (L_Non_Empty);
            Res_First := To_Unbounded_String (F_Reg);
         end;
      else
         Res_First := To_Unbounded_String (Emit_Index_Subtype_First_I64 (Ctx, Op_Base_T, 1));
      end if;

      Emit_Inst (Ctx.E, Tot_Len & " = add.i64 " & To_String (L_Len) & ", " & To_String (R_Len));
      Emit_Inst (Ctx.E, Sum_FL & " = add.i64 " & To_String (Res_First) & ", " & Tot_Len);
      Emit_Inst (Ctx.E, Res_Last_0 & " = sub.i64 " & Sum_FL & ", 1");
      if L_Is_Arr and then R_Is_Arr and then Length (L_Non_Emp) > 0 then
         declare
            Sel_L : constant String := Next_Reg (Ctx.E, "clst");
         begin
            Emit_Inst (Ctx.E, Sel_L & " = select.i64 " & To_String (L_Non_Emp) & ", " & Res_Last_0 & ", " & To_String (R_Hi));
            Res_Last := To_Unbounded_String (Sel_L);
         end;
      else
         Res_Last := To_Unbounded_String (Res_Last_0);
      end if;

      -- RM 4.5.3(5,7) / ACVC C45345C: When result is non-null, both bounds must belong
      -- to the index subtype of the base array type (else Constraint_Error).
      if Ctx.Enable_Checks and then Node_Valid (Op_Base_T) then
         declare
            Base_T   : constant Node_Id   := Op_Base_T;
            Base_TI  : constant Type_Info := Get_Type_Info (Ctx, Base_T);
            Idx_Lo   : Unbounded_String;
            Idx_Hi   : Unbounded_String;
            Use_Uns  : Boolean := False;
         begin
            if Base_TI.Kind = TK_Constrained_Array then
               declare
                  Dummy_B : Expr_Val;
               begin
                  Dummy_B.Ada_Type := Base_T;
                  Dummy_B.NDims    := 1;
                  Get_Array_Dim_Bounds (Ctx, Dummy_B, 1, Idx_Lo, Idx_Hi);
                  if Node_Valid (Base_TI.Dims (1).Idx_Type) then
                     declare
                        ITI : constant Type_Info := Get_Type_Info (Ctx, Base_TI.Dims (1).Idx_Type);
                     begin
                        Use_Uns := ITI.Is_Unsigned and then not ITI.Has_Enum_Rep
                          and then Int_Bits_Of_Pir (To_String (ITI.Pir_Type)) = 64;
                     end;
                  end if;
               end;
            else
               declare
                  Idx_T : constant Node_Id := Array_Index_Type (Base_T, 1);
               begin
                  if Node_Valid (Idx_T) then
                     declare
                        IPir, ILo, IHi : Unbounded_String;
                        ITI : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
                     begin
                        Emit_Type_Bounds (Ctx, Idx_T, IPir, ILo, IHi);
                        if Length (ILo) > 0 and then Length (IHi) > 0 then
                           if ITI.Has_Enum_Rep then
                              ILo := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (ILo), To_String (IPir), Idx_T));
                              IHi := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (IHi), To_String (IPir), Idx_T));
                              Idx_Lo := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (ILo), To_String (IPir), False));
                              Idx_Hi := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (IHi), To_String (IPir), False));
                           else
                              Idx_Lo := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (ILo), To_String (IPir), ITI.Is_Unsigned));
                              Idx_Hi := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (IHi), To_String (IPir), ITI.Is_Unsigned));
                              Use_Uns := ITI.Is_Unsigned and then Int_Bits_Of_Pir (To_String (ITI.Pir_Type)) = 64;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;

            if Length (Idx_Lo) > 0 and then Length (Idx_Hi) > 0 then
               declare
                  Non_Null : constant String := Next_Reg (Ctx.E, "cnn");
                  Lo_Bad   : constant String := Next_Reg (Ctx.E, "clb");
                  Hi_Bad   : constant String := Next_Reg (Ctx.E, "chb");
                  Wrap_Bad : constant String := Next_Reg (Ctx.E, "cwb");
                  B1       : constant String := Next_Reg (Ctx.E, "cb1");
                  B2       : constant String := Next_Reg (Ctx.E, "cb2");
                  Fail_C   : constant String := Next_Reg (Ctx.E, "cfl");
                  Sfx      : constant String := A95_Containers.Sel_Str (Use_Uns, "_u.i64 ", "_s.i64 ");
               begin
                  Emit_Inst (Ctx.E, Non_Null & " = cmp_gt_s.i64 " & Tot_Len & ", 0");
                  Emit_Inst (Ctx.E, Lo_Bad   & " = cmp_lt" & Sfx & To_String (Res_First) & ", " & To_String (Idx_Lo));
                  Emit_Inst (Ctx.E, Hi_Bad   & " = cmp_gt" & Sfx & To_String (Res_Last) & ", " & To_String (Idx_Hi));
                  Emit_Inst (Ctx.E, Wrap_Bad & " = cmp_lt" & Sfx & To_String (Res_Last) & ", " & To_String (Res_First));
                  Emit_Inst (Ctx.E, B1       & " = or.i8 " & Lo_Bad & ", " & Hi_Bad);
                  Emit_Inst (Ctx.E, B2       & " = or.i8 " & B1 & ", " & Wrap_Bad);
                  Emit_Inst (Ctx.E, Fail_C   & " = and.i8 " & Non_Null & ", " & B2);
                  Emit_Check_Fail_If (Ctx, Fail_C, Constraint_Error_Tag (Ctx));
               end;
            end if;
         end;
      end if;

      -- Allocate on secondary stack
      if Res_TI.Is_Bit_Packed then
         declare
            P7 : constant String := Next_Reg (Ctx.E, "cp7");
         begin
            Emit_Inst (Ctx.E, P7 & " = add.i64 " & Tot_Len & ", 7");
            Emit_Inst (Ctx.E, Tot_Bytes & " = shr.i64 " & P7 & ", 3");
            Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & Tot_Bytes & ", 1");
            Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_Sz & ", 1", "ptr", Res_Ptr);
            Emit_Guarded_Memset_Zero (Ctx, To_String (Res_Ptr), Tot_Bytes, 1);
         end;

         declare
            procedure Emit_Copy_Bit_Span (Src_Val : Expr_Val; Is_Arr : Boolean; Dst_Off, Cnt_Reg : String) is
            begin
               if Is_Arr then
                  declare
                     IV_Slot : constant String := Next_Reg (Ctx.E, "cbci");
                     Hdr_Lbl : constant String := Next_Label (Ctx.E, "cbc_h");
                     Bdy_Lbl : constant String := Next_Label (Ctx.E, "cbc_b");
                     End_Lbl : constant String := Next_Label (Ctx.E, "cbc_e");
                     Cur_I   : constant String := Next_Reg (Ctx.E, "cbcc");
                     Cond    : constant String := Next_Reg (Ctx.E, "cbck");
                     S_Idx   : Unbounded_String;
                     D_Idx   : constant String := Next_Reg (Ctx.E, "cbdi");
                     Bit_V   : Unbounded_String;
                     Nxt_I   : constant String := Next_Reg (Ctx.E, "cbcn");
                  begin
                     Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                     Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

                     Emit_Label (Ctx.E, Hdr_Lbl);
                     Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                     Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & Cnt_Reg);
                     Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_Lbl & ", " & End_Lbl);

                     Emit_Label (Ctx.E, Bdy_Lbl);
                     if Src_Val.Is_Bit_Packed and then Length (Src_Val.Bit_Idx_Reg) > 0 then
                        declare
                           SI : constant String := Next_Reg (Ctx.E, "cbsi");
                        begin
                           Emit_Inst (Ctx.E, SI & " = add.i64 " & To_String (Src_Val.Bit_Idx_Reg) & ", " & Cur_I);
                           S_Idx := To_Unbounded_String (SI);
                        end;
                     else
                        S_Idx := To_Unbounded_String (Cur_I);
                     end if;
                     Bit_V := To_Unbounded_String (Emit_Read_Bit (Ctx, To_String (Src_Val.Reg), To_String (S_Idx)));
                     Emit_Inst (Ctx.E, D_Idx & " = add.i64 " & Dst_Off & ", " & Cur_I);
                     Emit_Write_Bit (Ctx, To_String (Res_Ptr), D_Idx, To_String (Bit_V));
                     Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                     Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

                     Emit_Label (Ctx.E, End_Lbl);
                  end;
               else
                  declare
                     B8 : constant String := Emit_Int_Convert (Ctx, To_String (Src_Val.Reg), To_String (Src_Val.Pir_Type), "i8", True);
                  begin
                     if Ctx.Enable_Checks and then Node_Valid (Elem_T) then
                        Emit_Range_Check (Ctx, B8, "i8", Elem_T);
                     end if;
                     Emit_Write_Bit (Ctx, To_String (Res_Ptr), Dst_Off, B8);
                  end;
               end if;
            end Emit_Copy_Bit_Span;

            Zero_Off : constant String := Emit_Int_Const (Ctx, 0, "i64", "cbz");
         begin
            Emit_Copy_Bit_Span (LV, L_Is_Arr, Zero_Off, To_String (L_Len));
            Emit_Copy_Bit_Span (RV, R_Is_Arr, To_String (L_Len), To_String (R_Len));
         end;

         Res.Kind           := EK_Slice;
         Res.Reg            := Res_Ptr;
         Res.Pir_Type       := To_Unbounded_String ("ptr");
         Res.Ada_Type       := Eff_T;
         Res.Align          := 1;
         Res.NDims          := 1;
         Res.First_Regs (1) := Res_First;
         Res.Last_Regs (1)  := Res_Last;
         Res.Is_Bit_Packed  := True;
         return Res;
      end if;

      if Elem_Sz = 1 then
         Emit_Inst (Ctx.E, Tot_Bytes & " = add.i64 " & Tot_Len & ", 0");
      else
         Emit_Inst (Ctx.E, Tot_Bytes & " = mul.i64 " & Tot_Len & ", " & Img (Elem_Sz));
      end if;
      Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & Tot_Bytes & ", 1");
      Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_Sz & ", " & Img (Elem_Al), "ptr", Res_Ptr);

      -- Helper to copy an array operand (deep-copying elements when Elem_T needs deep copy)
      declare
         Needs_Deep : constant Boolean := Type_Needs_Deep_Copy (Ctx, Elem_T);

         procedure Emit_Copy_Arr_Span (Dst_Base, Src_Base, Count_Reg : String) is
         begin
            if Needs_Deep then
               declare
                  IV_Slot : constant String := Next_Reg (Ctx.E, "cdci");
                  Hdr_Lbl : constant String := Next_Label (Ctx.E, "cdc_hdr");
                  Bdy_Lbl : constant String := Next_Label (Ctx.E, "cdc_bdy");
                  End_Lbl : constant String := Next_Label (Ctx.E, "cdc_end");
                  Cur_I   : constant String := Next_Reg (Ctx.E, "cdcc");
                  Cond    : constant String := Next_Reg (Ctx.E, "cdck");
                  Nxt_I   : constant String := Next_Reg (Ctx.E, "cdcn");
               begin
                  Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

                  Emit_Label (Ctx.E, Hdr_Lbl);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & Count_Reg);
                  Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_Lbl & ", " & End_Lbl);

                  Emit_Label (Ctx.E, Bdy_Lbl);
                  declare
                     DP : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, Dst_Base, Cur_I);
                     SP : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, Src_Base, Cur_I);
                     SV : Expr_Val;
                  begin
                     SV.Kind     := EK_Addr;
                     SV.Reg      := To_Unbounded_String (SP);
                     SV.Ada_Type := Elem_T;
                     SV.Pir_Type := Elem_TI.Pir_Type;
                     SV.Align    := Elem_Al;
                     A95_CG_Expr.Composite.Emit_Copy_Composite (Ctx, DP, SV, Elem_T, Is_Assign => False);
                  end;
                  Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

                  Emit_Label (Ctx.E, End_Lbl);
               end;
            else
               declare
                  Bytes : constant String := Next_Reg (Ctx.E, "cbyt");
               begin
                  if Elem_Sz = 1 then
                     Emit_Inst (Ctx.E, Bytes & " = add.i64 " & Count_Reg & ", 0");
                  else
                     Emit_Inst (Ctx.E, Bytes & " = mul.i64 " & Count_Reg & ", " & Img (Elem_Sz));
                  end if;
                  Emit_Guarded_Memcpy (Ctx, Dst_Base, Src_Base, Bytes, Elem_Al);
               end;
            end if;
         end Emit_Copy_Arr_Span;
      begin
         -- Copy Left into Res_Ptr
         if L_Is_Arr then
            Emit_Copy_Arr_Span (To_String (Res_Ptr), To_String (LV.Reg), To_String (L_Len));
         else
            if Elem_TI.Kind = TK_Scalar then
               Emit_Store_Scalar_To_Ptr (Ctx, To_String (Res_Ptr), LV, Elem_T, Elem_TI);
            else
               A95_CG_Expr.Composite.Emit_Copy_Composite (Ctx, To_String (Res_Ptr), LV, Elem_T, Is_Assign => False);
            end if;
         end if;

         -- Copy Right into Res_Ptr + L_Len * Elem_Sz
         declare
            Dst_R : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (Res_Ptr), To_String (L_Len));
         begin
            if R_Is_Arr then
               Emit_Copy_Arr_Span (Dst_R, To_String (RV.Reg), To_String (R_Len));
            else
               if Elem_TI.Kind = TK_Scalar then
                  Emit_Store_Scalar_To_Ptr (Ctx, Dst_R, RV, Elem_T, Elem_TI);
               else
                  A95_CG_Expr.Composite.Emit_Copy_Composite (Ctx, Dst_R, RV, Elem_T, Is_Assign => False);
               end if;
            end if;
         end;
      end;

      Res.Kind           := EK_Slice;
      Res.Reg            := Res_Ptr;
      Res.Pir_Type       := To_Unbounded_String ("ptr");
      Res.Ada_Type       := Eff_T;
      Res.Align          := Elem_Al;
      Res.NDims          := 1;
      Res.First_Regs (1) := Res_First;
      Res.Last_Regs (1)  := Res_Last;
      return Res;
   end Emit_Array_Concat;

   -- =========================================================================
   -- Emit_Array_Compare
   -- =========================================================================

   -- Internal recursive structural equality helper for array Expr_Vals (handles nested arrays!)
   function Emit_Array_Equal_Vals
     (Ctx : Context;
      LV  : Expr_Val;
      RV  : Expr_Val) return String
   is
      Arr_T    : Node_Id;
      Arr_TI   : Type_Info;
      ND       : Positive := 1;
      Elem_T   : Node_Id;
      Elem_TI  : Type_Info;
      Res_Slot : constant String    := Next_Reg (Ctx.E, "aeq_res");
      IV_Slot  : constant String    := Next_Reg (Ctx.E, "aeq_iv");
      Done_Lbl : constant String    := Next_Label (Ctx.E, "aeq_done");
      Hdr_Lbl  : constant String    := Next_Label (Ctx.E, "aeq_hdr");
      Bdy_Lbl  : constant String    := Next_Label (Ctx.E, "aeq_bdy");
      Fail_Lbl : constant String    := Next_Label (Ctx.E, "aeq_fail");
      L_Firsts : Str_Array;
      L_Lasts  : Str_Array;
      Tot_E    : Unbounded_String;
      Tot_B    : Unbounded_String;
   begin
      if Node_Valid (LV.Ada_Type) then
         Arr_T := LV.Ada_Type;
      else
         Arr_T := RV.Ada_Type;
      end if;
      Arr_TI := Get_Type_Info (Ctx, Arr_T);
      if LV.NDims > 0 then
         ND := LV.NDims;
      elsif Arr_TI.NDims > 0 then
         ND := Arr_TI.NDims;
      else
         ND := 1;
      end if;
      if Node_Valid (Arr_TI.Elem_Type)
        and then Get_Node (Arr_TI.Elem_Type).Elem_Kind = A_Definition
        and then Get_Node (Arr_TI.Elem_Type).Def_Kind = A_Subtype_Indication
        and then Node_Valid (Get_Node (Arr_TI.Elem_Type).C2)
      then
         Elem_T := Arr_TI.Elem_Type;
      else
         Elem_T := Array_Component_Type (Arr_T);
      end if;
      Elem_TI := Get_Type_Info (Ctx, Elem_T);
      Emit_Entry_Alloca (Ctx.E, Res_Slot & " = alloca.ptr 1, align 1");
      Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
      Emit_Inst (Ctx.E, "store.i8 1, " & Res_Slot & ", align 1");

      -- Verify all dimension lengths match (RM 4.5.2(24): any two null arrays are equal
      -- even if their per-dimension lengths differ, e.g. (2, 3, 0) vs (3, 0, 2)!)
      if ND = 1 then
         declare
            R_Lo, R_Hi : Unbounded_String;
            L_Len      : Unbounded_String;
            R_Len      : Unbounded_String;
            Eq_D       : constant String := Next_Reg (Ctx.E, "leq");
            Ok_D       : constant String := Next_Label (Ctx.E, "aeq_dok");
         begin
            Get_Array_Dim_Bounds (Ctx, LV, 1, L_Firsts (1), L_Lasts (1));
            Get_Array_Dim_Bounds (Ctx, RV, 1, R_Lo, R_Hi);
            L_Len := To_Unbounded_String
              (Emit_Dim_Len_I64 (Ctx, To_String (L_Firsts (1)), To_String (L_Lasts (1)), Is_Dim_Unsigned_64 (Ctx, LV.Ada_Type, 1)));
            R_Len := To_Unbounded_String
              (Emit_Dim_Len_I64 (Ctx, To_String (R_Lo), To_String (R_Hi), Is_Dim_Unsigned_64 (Ctx, RV.Ada_Type, 1)));
            Emit_Inst (Ctx.E, Eq_D & " = cmp_eq.i64 " & To_String (L_Len) & ", " & To_String (R_Len));
            Emit_Term (Ctx.E, "br " & Eq_D & ", " & Ok_D & ", " & Fail_Lbl);
            Emit_Label (Ctx.E, Ok_D);
         end;
      else
         declare
            All_Eq   : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "ae1"));
            L_Tot    : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "lt1"));
            R_Tot    : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "rt1"));
            L_Null   : constant String := Next_Reg (Ctx.E, "lnul");
            R_Null   : constant String := Next_Reg (Ctx.E, "rnul");
            Both_Nul : constant String := Next_Reg (Ctx.E, "bnul");
            Chk_Eq_L : constant String := Next_Label (Ctx.E, "aeq_chk");
            Ok_D     : constant String := Next_Label (Ctx.E, "aeq_dok");
         begin
            for D in 1 .. ND loop
               declare
                  R_Lo, R_Hi : Unbounded_String;
                  L_Len      : Unbounded_String;
                  R_Len      : Unbounded_String;
                  Eq_D       : constant String := Next_Reg (Ctx.E, "leq");
                  Nxt_Eq     : constant String := Next_Reg (Ctx.E, "aen");
                  NL_Tot     : constant String := Next_Reg (Ctx.E, "ltn");
                  NR_Tot     : constant String := Next_Reg (Ctx.E, "rtn");
               begin
                  Get_Array_Dim_Bounds (Ctx, LV, D, L_Firsts (D), L_Lasts (D));
                  Get_Array_Dim_Bounds (Ctx, RV, D, R_Lo, R_Hi);
                  L_Len := To_Unbounded_String
                    (Emit_Dim_Len_I64 (Ctx, To_String (L_Firsts (D)), To_String (L_Lasts (D)), Is_Dim_Unsigned_64 (Ctx, LV.Ada_Type, D)));
                  R_Len := To_Unbounded_String
                    (Emit_Dim_Len_I64 (Ctx, To_String (R_Lo), To_String (R_Hi), Is_Dim_Unsigned_64 (Ctx, RV.Ada_Type, D)));
                  Emit_Inst (Ctx.E, Eq_D   & " = cmp_eq.i64 " & To_String (L_Len) & ", " & To_String (R_Len));
                  Emit_Inst (Ctx.E, Nxt_Eq & " = and.i8 " & To_String (All_Eq) & ", " & Eq_D);
                  Emit_Inst (Ctx.E, NL_Tot & " = mul.i64 " & To_String (L_Tot) & ", " & To_String (L_Len));
                  Emit_Inst (Ctx.E, NR_Tot & " = mul.i64 " & To_String (R_Tot) & ", " & To_String (R_Len));
                  All_Eq := To_Unbounded_String (Nxt_Eq);
                  L_Tot  := To_Unbounded_String (NL_Tot);
                  R_Tot  := To_Unbounded_String (NR_Tot);
               end;
            end loop;
            Emit_Inst (Ctx.E, L_Null   & " = cmp_eq.i64 " & To_String (L_Tot) & ", 0");
            Emit_Inst (Ctx.E, R_Null   & " = cmp_eq.i64 " & To_String (R_Tot) & ", 0");
            Emit_Inst (Ctx.E, Both_Nul & " = and.i8 " & L_Null & ", " & R_Null);
            Emit_Term (Ctx.E, "br " & Both_Nul & ", " & Done_Lbl & ", " & Chk_Eq_L);
            Emit_Label (Ctx.E, Chk_Eq_L);
            Emit_Term (Ctx.E, "br " & To_String (All_Eq) & ", " & Ok_D & ", " & Fail_Lbl);
            Emit_Label (Ctx.E, Ok_D);
         end;
      end if;

      Emit_Array_Byte_Size
        (Ctx, L_Firsts, L_Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B,
         Is_Unsigned_64 => Arr_Dim_Unsigned_Flags (Ctx, LV.Ada_Type));
      Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
      Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

      Emit_Label (Ctx.E, Hdr_Lbl);
      declare
         Cur_I : constant String := Next_Reg (Ctx.E, "ai");
         Cond  : constant String := Next_Reg (Ctx.E, "acnd");
      begin
         Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
         Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
         Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_Lbl & ", " & Done_Lbl);

         Emit_Label (Ctx.E, Bdy_Lbl);
         declare
            Elem_Eq : Unbounded_String;
            Nxt_Lbl : constant String := Next_Label (Ctx.E, "aeq_nxt");
            Nxt_I   : constant String := Next_Reg (Ctx.E, "ani");
         begin
            if Arr_TI.Is_Bit_Packed then
               declare
                  I1  : Unbounded_String := To_Unbounded_String (Cur_I);
                  I2  : Unbounded_String := To_Unbounded_String (Cur_I);
                  B1  : Unbounded_String;
                  B2  : Unbounded_String;
                  EqR : constant String := Next_Reg (Ctx.E, "beq");
               begin
                  if LV.Is_Bit_Packed and then Length (LV.Bit_Idx_Reg) > 0 then
                     declare
                        T1 : constant String := Next_Reg (Ctx.E, "bi1");
                     begin
                        Emit_Inst (Ctx.E, T1 & " = add.i64 " & To_String (LV.Bit_Idx_Reg) & ", " & Cur_I);
                        I1 := To_Unbounded_String (T1);
                     end;
                  end if;
                  if RV.Is_Bit_Packed and then Length (RV.Bit_Idx_Reg) > 0 then
                     declare
                        T2 : constant String := Next_Reg (Ctx.E, "bi2");
                     begin
                        Emit_Inst (Ctx.E, T2 & " = add.i64 " & To_String (RV.Bit_Idx_Reg) & ", " & Cur_I);
                        I2 := To_Unbounded_String (T2);
                     end;
                  end if;
                  B1 := To_Unbounded_String (Emit_Read_Bit (Ctx, To_String (LV.Reg), To_String (I1)));
                  B2 := To_Unbounded_String (Emit_Read_Bit (Ctx, To_String (RV.Reg), To_String (I2)));
                  Emit_Inst (Ctx.E, EqR & " = cmp_eq.i8 " & To_String (B1) & ", " & To_String (B2));
                  Elem_Eq := To_Unbounded_String (EqR);
               end;
            else
               declare
                  P1 : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (LV.Reg), Cur_I);
                  P2 : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (RV.Reg), Cur_I);
               begin
                  if Elem_TI.Kind = TK_Scalar then
                     declare
                        V1  : constant String := Emit_Load_Scalar_From_Ptr (Ctx, P1, Elem_TI);
                        V2  : constant String := Emit_Load_Scalar_From_Ptr (Ctx, P2, Elem_TI);
                        EqR : constant String := Next_Reg (Ctx.E, "eeq");
                     begin
                        if Elem_TI.Is_Float then
                           Emit_Inst (Ctx.E, EqR & " = fcmp_oeq." & To_String (Elem_TI.Pir_Type) & " " & V1 & ", " & V2);
                        else
                           Emit_Inst (Ctx.E, EqR & " = cmp_eq." & To_String (Elem_TI.Pir_Type) & " " & V1 & ", " & V2);
                        end if;
                        Elem_Eq := To_Unbounded_String (EqR);
                     end;
                  elsif (Elem_TI.Kind = TK_Record or else Elem_TI.Kind = TK_Class_Wide) then
                     Elem_Eq := To_Unbounded_String (A95_CG_Expr.Composite.Emit_Record_Equal (Ctx, P1, P2, Elem_T));
                  elsif (Elem_TI.Kind = TK_Constrained_Array or else Elem_TI.Kind = TK_Unconstrained_Array) then
                     declare
                        SL, SR : Expr_Val;
                     begin
                        SL.Kind     := EK_Addr;
                        SL.Reg      := To_Unbounded_String (P1);
                        SL.Pir_Type := To_Unbounded_String ("ptr");
                        SL.Ada_Type := Elem_T;
                        SL.Align    := Safe_Align (Elem_TI.Align);
                        SL.NDims    := Elem_TI.NDims;
                        SR          := SL;
                        SR.Reg      := To_Unbounded_String (P2);
                        Elem_Eq     := To_Unbounded_String (Emit_Array_Equal_Vals (Ctx, SL, SR));
                     end;
                  elsif Elem_TI.Kind = TK_Fat_Subp then
                     declare
                        F1  : constant String := Next_Reg (Ctx.E, "fp1");
                        F2  : constant String := Next_Reg (Ctx.E, "fp2");
                        S1P : constant String := Next_Reg (Ctx.E, "sp1");
                        S2P : constant String := Next_Reg (Ctx.E, "sp2");
                        S1  : constant String := Next_Reg (Ctx.E, "sl1");
                        S2  : constant String := Next_Reg (Ctx.E, "sl2");
                        E1  : constant String := Next_Reg (Ctx.E, "fe1");
                        E2  : constant String := Next_Reg (Ctx.E, "fe2");
                        EqR : constant String := Next_Reg (Ctx.E, "feq");
                     begin
                        Emit_Inst (Ctx.E, F1 & " = load.ptr " & P1 & ", align 8");
                        Emit_Inst (Ctx.E, F2 & " = load.ptr " & P2 & ", align 8");
                        Emit_Inst (Ctx.E, S1P & " = ptr_add.i64 " & P1 & ", 8");
                        Emit_Inst (Ctx.E, S2P & " = ptr_add.i64 " & P2 & ", 8");
                        Emit_Inst (Ctx.E, S1 & " = load.ptr " & S1P & ", align 8");
                        Emit_Inst (Ctx.E, S2 & " = load.ptr " & S2P & ", align 8");
                        Emit_Inst (Ctx.E, E1 & " = cmp_eq.ptr " & F1 & ", " & F2);
                        Emit_Inst (Ctx.E, E2 & " = cmp_eq.ptr " & S1 & ", " & S2);
                        Emit_Inst (Ctx.E, EqR & " = and.i8 " & E1 & ", " & E2);
                        Elem_Eq := To_Unbounded_String (EqR);
                     end;
                  else
                     Elem_Eq := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "eeq"));
                  end if;
               end;
            end if;

            Emit_Term (Ctx.E, "br " & To_String (Elem_Eq) & ", " & Nxt_Lbl & ", " & Fail_Lbl);
            Emit_Label (Ctx.E, Nxt_Lbl);
            Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
            Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
            Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);
         end;
      end;

      Emit_Label (Ctx.E, Fail_Lbl);
      Emit_Inst (Ctx.E, "store.i8 0, " & Res_Slot & ", align 1");
      Emit_Term (Ctx.E, "jmp " & Done_Lbl);

      Emit_Label (Ctx.E, Done_Lbl);
      declare
         Out_R : constant String := Next_Reg (Ctx.E, "aeq");
      begin
         Emit_Inst (Ctx.E, Out_R & " = load.i8 " & Res_Slot & ", align 1");
         return Out_R;
      end;
   end Emit_Array_Equal_Vals;

   function Emit_Array_Compare
     (Ctx   : Context;
      Op    : String;
      Left  : Node_Id;
      Right : Node_Id) return Expr_Val
   is
      LV     : constant Expr_Val := Emit_Expr (Ctx, Left);
      RV     : constant Expr_Val := Emit_Expr (Ctx, Right);
      Res    : Expr_Val;
   begin
      Res.Kind     := EK_Scalar;
      Res.Pir_Type := To_Unbounded_String ("i8");
      Res.Ada_Type := Ctx.Sem.Std.Boolean_Decl;
      Res.Align    := 1;

      if Op = "=" or else Op = "/=" then
         declare
            Eq_R : constant String := Emit_Array_Equal_Vals (Ctx, LV, RV);
         begin
            if Op = "/=" then
               declare
                  Neq_R : constant String := Next_Reg (Ctx.E, "aneq");
               begin
                  Emit_Inst (Ctx.E, Neq_R & " = xor.i8 " & Eq_R & ", 1");
                  Res.Reg := To_Unbounded_String (Neq_R);
               end;
            else
               Res.Reg := To_Unbounded_String (Eq_R);
            end if;
            return Res;
         end;
      end if;

      -- Lexicographical ordering (<, <=, >, >=) on 1D discrete arrays (RM 4.5.2(26))
      declare
         Arr_T    : Node_Id;
         Arr_TI   : Type_Info;
         Elem_T   : Node_Id;
         Elem_TI  : Type_Info;
         L_Lo, L_Hi : Unbounded_String;
         R_Lo, R_Hi : Unbounded_String;
         Res_Slot : constant String := Next_Reg (Ctx.E, "alx_res");
         IV_Slot  : constant String := Next_Reg (Ctx.E, "alx_iv");
         Hdr_Lbl  : constant String := Next_Label (Ctx.E, "alx_hdr");
         Bdy_Lbl  : constant String := Next_Label (Ctx.E, "alx_bdy");
         Diff_Lbl : constant String := Next_Label (Ctx.E, "alx_dif");
         Nxt_Lbl  : constant String := Next_Label (Ctx.E, "alx_nxt");
         Pfx_Lbl  : constant String := Next_Label (Ctx.E, "alx_pfx");
         Done_Lbl : constant String := Next_Label (Ctx.E, "alx_done");
         Min_Len  : constant String := Next_Reg (Ctx.E, "almin");
         Cur_I    : constant String := Next_Reg (Ctx.E, "ali");
         Cond     : constant String := Next_Reg (Ctx.E, "alcnd");
         Nxt_I    : constant String := Next_Reg (Ctx.E, "alni");
         Out_R    : constant String := Next_Reg (Ctx.E, "alx");
      begin
         if Node_Valid (LV.Ada_Type) then
            Arr_T := LV.Ada_Type;
         else
            Arr_T := RV.Ada_Type;
         end if;
         Arr_TI  := Get_Type_Info (Ctx, Arr_T);
         Elem_T  := Array_Component_Type (Arr_T);
         Elem_TI := Get_Type_Info (Ctx, Elem_T);
         Get_Array_Dim_Bounds (Ctx, LV, 1, L_Lo, L_Hi);
         Get_Array_Dim_Bounds (Ctx, RV, 1, R_Lo, R_Hi);
         declare
            L_Len     : constant String :=
              Emit_Dim_Len_I64 (Ctx, To_String (L_Lo), To_String (L_Hi), Is_Dim_Unsigned_64 (Ctx, LV.Ada_Type, 1));
            R_Len     : constant String :=
              Emit_Dim_Len_I64 (Ctx, To_String (R_Lo), To_String (R_Hi), Is_Dim_Unsigned_64 (Ctx, RV.Ada_Type, 1));
            Cmp_Op_U  : Unbounded_String;
            Len_Op_U  : Unbounded_String;
            Elem_Ty_U : Unbounded_String;
            V1, V2    : Unbounded_String;
         begin
            if Op = "<" or else Op = "<=" then
               Cmp_Op_U := To_Unbounded_String (A95_Containers.Sel_Str (Elem_TI.Is_Unsigned, "cmp_lt_u", "cmp_lt_s"));
            else
               Cmp_Op_U := To_Unbounded_String (A95_Containers.Sel_Str (Elem_TI.Is_Unsigned, "cmp_gt_u", "cmp_gt_s"));
            end if;
            if Op = "<" then
               Len_Op_U := To_Unbounded_String ("cmp_lt_s");
            elsif Op = "<=" then
               Len_Op_U := To_Unbounded_String ("cmp_le_s");
            elsif Op = ">" then
               Len_Op_U := To_Unbounded_String ("cmp_gt_s");
            else
               Len_Op_U := To_Unbounded_String ("cmp_ge_s");
            end if;
            if Arr_TI.Is_Bit_Packed then
               Elem_Ty_U := To_Unbounded_String ("i8");
            else
               Elem_Ty_U := Elem_TI.Pir_Type;
            end if;
            declare
               Cmp_Op  : constant String := To_String (Cmp_Op_U);
               Len_Op  : constant String := To_String (Len_Op_U);
               Elem_Ty : constant String := To_String (Elem_Ty_U);
            begin
               Emit_Entry_Alloca (Ctx.E, Res_Slot & " = alloca.ptr 1, align 1");
               Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
               Emit_Inst (Ctx.E, Min_Len & " = min_s.i64 " & L_Len & ", " & R_Len);
               Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
               Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

               Emit_Label (Ctx.E, Hdr_Lbl);
               Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
               Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & Min_Len);
               Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_Lbl & ", " & Pfx_Lbl);

               Emit_Label (Ctx.E, Bdy_Lbl);
               if Arr_TI.Is_Bit_Packed then
                  declare
                     I1 : Unbounded_String := To_Unbounded_String (Cur_I);
                     I2 : Unbounded_String := To_Unbounded_String (Cur_I);
                  begin
                     if LV.Is_Bit_Packed and then Length (LV.Bit_Idx_Reg) > 0 then
                        declare
                           T1 : constant String := Next_Reg (Ctx.E, "bi1");
                        begin
                           Emit_Inst (Ctx.E, T1 & " = add.i64 " & To_String (LV.Bit_Idx_Reg) & ", " & Cur_I);
                           I1 := To_Unbounded_String (T1);
                        end;
                     end if;
                     if RV.Is_Bit_Packed and then Length (RV.Bit_Idx_Reg) > 0 then
                        declare
                           T2 : constant String := Next_Reg (Ctx.E, "bi2");
                        begin
                           Emit_Inst (Ctx.E, T2 & " = add.i64 " & To_String (RV.Bit_Idx_Reg) & ", " & Cur_I);
                           I2 := To_Unbounded_String (T2);
                        end;
                     end if;
                     V1 := To_Unbounded_String (Emit_Read_Bit (Ctx, To_String (LV.Reg), To_String (I1)));
                     V2 := To_Unbounded_String (Emit_Read_Bit (Ctx, To_String (RV.Reg), To_String (I2)));
                  end;
               else
                  declare
                     P1 : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (LV.Reg), Cur_I);
                     P2 : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (RV.Reg), Cur_I);
                  begin
                     V1 := To_Unbounded_String (Emit_Load_Scalar_From_Ptr (Ctx, P1, Elem_TI));
                     V2 := To_Unbounded_String (Emit_Load_Scalar_From_Ptr (Ctx, P2, Elem_TI));
                  end;
               end if;

               declare
                  Eq_E : constant String := Next_Reg (Ctx.E, "aleq");
               begin
                  Emit_Inst (Ctx.E, Eq_E & " = cmp_eq." & Elem_Ty & " " & To_String (V1) & ", " & To_String (V2));
                  Emit_Term (Ctx.E, "br " & Eq_E & ", " & Nxt_Lbl & ", " & Diff_Lbl);
               end;

               Emit_Label (Ctx.E, Diff_Lbl);
               declare
                  Ord_R : constant String := Next_Reg (Ctx.E, "alord");
               begin
                  Emit_Inst (Ctx.E, Ord_R & " = " & Cmp_Op & "." & Elem_Ty & " " & To_String (V1) & ", " & To_String (V2));
                  Emit_Inst (Ctx.E, "store.i8 " & Ord_R & ", " & Res_Slot & ", align 1");
                  Emit_Term (Ctx.E, "jmp " & Done_Lbl);
               end;

               Emit_Label (Ctx.E, Nxt_Lbl);
               Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
               Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
               Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

               Emit_Label (Ctx.E, Pfx_Lbl);
               declare
                  Pfx_R : constant String := Next_Reg (Ctx.E, "alpfx");
               begin
                  Emit_Inst (Ctx.E, Pfx_R & " = " & Len_Op & ".i64 " & L_Len & ", " & R_Len);
                  Emit_Inst (Ctx.E, "store.i8 " & Pfx_R & ", " & Res_Slot & ", align 1");
                  Emit_Term (Ctx.E, "jmp " & Done_Lbl);
               end;

               Emit_Label (Ctx.E, Done_Lbl);
               Emit_Inst (Ctx.E, Out_R & " = load.i8 " & Res_Slot & ", align 1");
               Res.Reg := To_Unbounded_String (Out_R);
               return Res;
            end;
         end;
      end;
   end Emit_Array_Compare;

   -- =========================================================================
   -- Emit_Array_Logical
   -- =========================================================================

   function Emit_Array_Logical
     (Ctx      : Context;
      Op       : String;
      Left     : Node_Id;
      Right    : Node_Id;
      Res_Type : Node_Id) return Expr_Val
   is
      Is_Not     : constant Boolean := (Op = "not" or else not Node_Valid (Right));
      Op_Left    : Node_Id := Right;
      LV         : Expr_Val;
      RV         : Expr_Val;
      Eff_T      : Node_Id := Nil_Node_Id;
      Arr_TI     : Type_Info;
      Elem_T     : Node_Id;
      Elem_TI    : Type_Info;
      Elem_Sz    : Natural;
      Elem_Al    : Positive := 1;
      L_Lo, L_Hi : Unbounded_String;
      Res_Ptr    : Unbounded_String;
      IV_Slot    : constant String := Next_Reg (Ctx.E, "alog_iv");
      Hdr_Lbl    : constant String := Next_Label (Ctx.E, "alog_hdr");
      Bdy_Lbl    : constant String := Next_Label (Ctx.E, "alog_bdy");
      End_Lbl    : constant String := Next_Label (Ctx.E, "alog_end");
      Cur_I      : constant String := Next_Reg (Ctx.E, "ali");
      Cond       : constant String := Next_Reg (Ctx.E, "alc");
      Nxt_I      : constant String := Next_Reg (Ctx.E, "alni");
      Res        : Expr_Val;
   begin
      if Node_Valid (Left) then
         Op_Left := Left;
      end if;
      LV := Emit_Expr (Ctx, Op_Left);
      if Node_Valid (Res_Type) then
         Eff_T := Res_Type;
      elsif Node_Valid (LV.Ada_Type) then
         Eff_T := LV.Ada_Type;
      end if;
      Arr_TI  := Get_Type_Info (Ctx, Eff_T);
      Elem_T  := Array_Component_Type (Eff_T);
      Elem_TI := Get_Type_Info (Ctx, Elem_T);
      Elem_Sz := Elem_Storage_Size (Elem_TI);
      if Arr_TI.Is_Bit_Packed then
         Elem_Al := 1;
      else
         Elem_Al := Safe_Align (Elem_Storage_Align (Elem_TI));
      end if;
      if not Is_Not then
         RV := Emit_Expr (Ctx, Right);
         Emit_Array_Length_Check (Ctx, LV, RV, 1);
      end if;

      Get_Array_Dim_Bounds (Ctx, LV, 1, L_Lo, L_Hi);
      declare
         Len      : constant String :=
           Emit_Dim_Len_I64 (Ctx, To_String (L_Lo), To_String (L_Hi), Is_Dim_Unsigned_64 (Ctx, LV.Ada_Type, 1));
         Tot_B    : Unbounded_String;
         Alloc_Sz : constant String := Next_Reg (Ctx.E, "alasz");
      begin
         if Arr_TI.Is_Bit_Packed then
            Tot_B := To_Unbounded_String (Emit_Packed_Byte_Size (Ctx, Len));
         elsif Elem_Sz = 1 then
            Tot_B := To_Unbounded_String (Len);
         else
            declare
               Bs : constant String := Next_Reg (Ctx.E, "albs");
            begin
               Emit_Inst (Ctx.E, Bs & " = mul.i64 " & Len & ", " & Img (Elem_Sz));
               Tot_B := To_Unbounded_String (Bs);
            end;
         end if;

         Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_Sz & ", " & Img (Elem_Al), "ptr", Res_Ptr);
         if Arr_TI.Is_Bit_Packed then
            Emit_Guarded_Memset_Zero (Ctx, To_String (Res_Ptr), To_String (Tot_B), 1);
         end if;

         Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
         Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

         Emit_Label (Ctx.E, Hdr_Lbl);
         Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
         Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & Len);
         Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_Lbl & ", " & End_Lbl);

         Emit_Label (Ctx.E, Bdy_Lbl);
         declare
            B1  : Unbounded_String;
            B2  : Unbounded_String;
            Out_B : constant String := Next_Reg (Ctx.E, "alob");
         begin
            if Arr_TI.Is_Bit_Packed then
               declare
                  I1 : Unbounded_String := To_Unbounded_String (Cur_I);
               begin
                  if LV.Is_Bit_Packed and then Length (LV.Bit_Idx_Reg) > 0 then
                     declare
                        T1 : constant String := Next_Reg (Ctx.E, "bi1");
                     begin
                        Emit_Inst (Ctx.E, T1 & " = add.i64 " & To_String (LV.Bit_Idx_Reg) & ", " & Cur_I);
                        I1 := To_Unbounded_String (T1);
                     end;
                  end if;
                  B1 := To_Unbounded_String (Emit_Read_Bit (Ctx, To_String (LV.Reg), To_String (I1)));
               end;
               if not Is_Not then
                  declare
                     I2 : Unbounded_String := To_Unbounded_String (Cur_I);
                  begin
                     if RV.Is_Bit_Packed and then Length (RV.Bit_Idx_Reg) > 0 then
                        declare
                           T2 : constant String := Next_Reg (Ctx.E, "bi2");
                        begin
                           Emit_Inst (Ctx.E, T2 & " = add.i64 " & To_String (RV.Bit_Idx_Reg) & ", " & Cur_I);
                           I2 := To_Unbounded_String (T2);
                        end;
                     end if;
                     B2 := To_Unbounded_String (Emit_Read_Bit (Ctx, To_String (RV.Reg), To_String (I2)));
                  end;
               end if;
            else
               declare
                  Elem_Pir : constant String := To_String (Elem_TI.Pir_Type);
                  P1       : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (LV.Reg), Cur_I);
                  L1       : constant String := Emit_Load_Scalar_From_Ptr (Ctx, P1, Elem_TI);
                  N1       : Unbounded_String := To_Unbounded_String (L1);
               begin
                  if Elem_TI.Has_Enum_Rep then
                     N1 := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, L1, Elem_Pir, Elem_T));
                  end if;
                  if Elem_Pir = "i8" then
                     B1 := N1;
                  else
                     B1 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (N1), Elem_Pir, "i8", True));
                  end if;
                  if not Is_Not then
                     declare
                        P2 : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (RV.Reg), Cur_I);
                        L2 : constant String := Emit_Load_Scalar_From_Ptr (Ctx, P2, Elem_TI);
                        N2 : Unbounded_String := To_Unbounded_String (L2);
                     begin
                        if Elem_TI.Has_Enum_Rep then
                           N2 := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, L2, Elem_Pir, Elem_T));
                        end if;
                        if Elem_Pir = "i8" then
                           B2 := N2;
                        else
                           B2 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (N2), Elem_Pir, "i8", True));
                        end if;
                     end;
                  end if;
               end;
            end if;

            if Is_Not then
               Emit_Inst (Ctx.E, Out_B & " = xor.i8 " & To_String (B1) & ", 1");
            elsif Op = "and" then
               Emit_Inst (Ctx.E, Out_B & " = and.i8 " & To_String (B1) & ", " & To_String (B2));
            elsif Op = "or" then
               Emit_Inst (Ctx.E, Out_B & " = or.i8 " & To_String (B1) & ", " & To_String (B2));
            else
               Emit_Inst (Ctx.E, Out_B & " = xor.i8 " & To_String (B1) & ", " & To_String (B2));
            end if;

            if Arr_TI.Is_Bit_Packed then
               if Ctx.Enable_Checks then
                  Emit_Range_Check (Ctx, Out_B, "i8", Elem_T);
               end if;
               Emit_Write_Bit (Ctx, To_String (Res_Ptr), Cur_I, Out_B);
            elsif Elem_TI.Has_Enum_Rep then
               declare
                  Elem_Pir  : constant String := To_String (Elem_TI.Pir_Type);
                  Out_Rep   : constant String := Emit_Enum_Pos_To_Rep (Ctx, Out_B, "i8", Elem_T);
                  DP        : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (Res_Ptr), Cur_I);
                  Store_Pir : constant String := Elem_Storage_Pir_Type (Ctx, Elem_TI);
                  SV        : Unbounded_String := To_Unbounded_String (Out_Rep);
               begin
                  if Store_Pir /= Elem_Pir then
                     SV := To_Unbounded_String
                       (Emit_Int_Convert (Ctx, Out_Rep, Elem_Pir, Store_Pir, Elem_TI.Is_Unsigned));
                  end if;
                  if Ctx.Enable_Checks then
                     Emit_Range_Check (Ctx, Out_Rep, Elem_Pir, Elem_T);
                  end if;
                  Emit_Inst (Ctx.E, "store." & Store_Pir & " " & To_String (SV) & ", " & DP & ", align " & Img (Elem_Al));
               end;
            else
               -- RM 4.5.1(7), 4.5.6(5): Check each result component against the array's component subtype
               if Ctx.Enable_Checks then
                  Emit_Range_Check (Ctx, Out_B, "i8", Elem_T);
               end if;
               declare
                  DP        : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (Res_Ptr), Cur_I);
                  Store_Pir : constant String := Elem_Storage_Pir_Type (Ctx, Elem_TI);
                  SV        : Unbounded_String := To_Unbounded_String (Out_B);
               begin
                  if Store_Pir /= "i8" then
                     SV := To_Unbounded_String (Emit_Int_Convert (Ctx, Out_B, "i8", Store_Pir, True));
                  end if;
                  Emit_Inst (Ctx.E, "store." & Store_Pir & " " & To_String (SV) & ", " & DP & ", align " & Img (Elem_Al));
               end;
            end if;
         end;

         Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
         Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & Hdr_Lbl);

         Emit_Label (Ctx.E, End_Lbl);
      end;

      Res.Kind           := EK_Slice;
      Res.Reg            := Res_Ptr;
      Res.Pir_Type       := To_Unbounded_String ("ptr");
      Res.Ada_Type       := Eff_T;
      Res.Align          := Elem_Al;
      Res.NDims          := 1;
      Res.First_Regs (1) := L_Lo;
      Res.Last_Regs (1)  := L_Hi;
      Res.Is_Bit_Packed  := Arr_TI.Is_Bit_Packed;
      return Res;
   end Emit_Array_Logical;

   -- =========================================================================
   -- Emit_Array_Length_Check
   -- =========================================================================

   procedure Emit_Array_Length_Check
     (Ctx   : Context;
      LHS   : Expr_Val;
      RHS   : Expr_Val;
      NDims : Natural)
   is
   begin
      if not Ctx.Enable_Checks or else NDims = 0 then
         return;
      end if;

      for D in 1 .. NDims loop
         declare
            L_Lo, L_Hi : Unbounded_String;
            R_Lo, R_Hi : Unbounded_String;
            L_Len      : Unbounded_String;
            R_Len      : Unbounded_String;
            Neq        : constant String := Next_Reg (Ctx.E, "lneq");
         begin
            Get_Array_Dim_Bounds (Ctx, LHS, D, L_Lo, L_Hi);
            Get_Array_Dim_Bounds (Ctx, RHS, D, R_Lo, R_Hi);
            L_Len := To_Unbounded_String
              (Emit_Dim_Len_I64 (Ctx, To_String (L_Lo), To_String (L_Hi), Is_Dim_Unsigned_64 (Ctx, LHS.Ada_Type, D)));
            R_Len := To_Unbounded_String
              (Emit_Dim_Len_I64 (Ctx, To_String (R_Lo), To_String (R_Hi), Is_Dim_Unsigned_64 (Ctx, RHS.Ada_Type, D)));
            Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (L_Len) & ", " & To_String (R_Len));
            Emit_Check_Fail_If (Ctx, Neq, "array length check");
         end;
      end loop;
   end Emit_Array_Length_Check;

   -- =========================================================================
   -- Emit_Store_Arr_Desc & Emit_Unpack_Arr_Desc
   -- =========================================================================

   procedure Emit_Store_Arr_Desc
     (Ctx      : Context;
      Desc_Ptr : String;
      Data_Ptr : String;
      Firsts   : Str_Array;
      Lasts    : Str_Array;
      ND       : Natural)
   is
      Desc_Ty : constant String := Get_Arr_Desc_Type (Ctx, ND);
      pragma Unreferenced (Desc_Ty);
   begin
      Emit_Inst (Ctx.E, "store.ptr " & Data_Ptr & ", " & Desc_Ptr & ", align 8");
      for D in 1 .. ND loop
         declare
            Off_Lo : constant Natural := 8 + (D - 1) * 16;
            Off_Hi : constant Natural := 16 + (D - 1) * 16;
            P_Lo   : constant String  := Next_Reg (Ctx.E, "dlo");
            P_Hi   : constant String  := Next_Reg (Ctx.E, "dhi");
         begin
            Emit_Inst (Ctx.E, P_Lo & " = ptr_add.i64 " & Desc_Ptr & ", " & Img (Off_Lo));
            Emit_Inst (Ctx.E, "store.i64 " & To_String (Firsts (D)) & ", " & P_Lo & ", align 8");
            Emit_Inst (Ctx.E, P_Hi & " = ptr_add.i64 " & Desc_Ptr & ", " & Img (Off_Hi));
            Emit_Inst (Ctx.E, "store.i64 " & To_String (Lasts (D)) & ", " & P_Hi & ", align 8");
         end;
      end loop;
   end Emit_Store_Arr_Desc;

   procedure Emit_Unpack_Arr_Desc
     (Ctx      : Context;
      Desc_Ptr : String;
      Des_T    : Node_Id;
      Out_Val  : out Expr_Val)
   is
      Des_TI    : constant Type_Info := Get_Type_Info (Ctx, Des_T);
      ND        : Natural := 1;
      Desc_Ty_U : Unbounded_String;
      Data_Ptr  : constant String    := Next_Reg (Ctx.E, "udata");
      Empty_Val : Expr_Val;
   begin
      if Des_TI.NDims > 0 then
         ND := Des_TI.NDims;
      elsif Node_Valid (Des_T) then
         ND := Array_Dimensions (Des_T);
      end if;
      Desc_Ty_U := To_Unbounded_String (Get_Arr_Desc_Type (Ctx, ND));
      pragma Unreferenced (Desc_Ty_U);
      Emit_Inst (Ctx.E, Data_Ptr & " = load.ptr " & Desc_Ptr & ", align 8");
      Out_Val          := Empty_Val;
      Out_Val.Kind     := EK_Slice;
      Out_Val.Reg      := To_Unbounded_String (Data_Ptr);
      Out_Val.Pir_Type := To_Unbounded_String ("ptr");
      Out_Val.Ada_Type := Des_T;
      Out_Val.Align    := Safe_Align (Des_TI.Align);
      Out_Val.NDims    := ND;

      for D in 1 .. ND loop
         declare
            Off_Lo : constant Natural := 8 + (D - 1) * 16;
            Off_Hi : constant Natural := 16 + (D - 1) * 16;
            P_Lo   : constant String  := Next_Reg (Ctx.E, "ulo");
            P_Hi   : constant String  := Next_Reg (Ctx.E, "uhi");
            V_Lo   : constant String  := Next_Reg (Ctx.E, "lo");
            V_Hi   : constant String  := Next_Reg (Ctx.E, "hi");
         begin
            Emit_Inst (Ctx.E, P_Lo & " = ptr_add.i64 " & Desc_Ptr & ", " & Img (Off_Lo));
            Emit_Inst (Ctx.E, V_Lo & " = load.i64 " & P_Lo & ", align 8");
            Emit_Inst (Ctx.E, P_Hi & " = ptr_add.i64 " & Desc_Ptr & ", " & Img (Off_Hi));
            Emit_Inst (Ctx.E, V_Hi & " = load.i64 " & P_Hi & ", align 8");
            Out_Val.First_Regs (D) := To_Unbounded_String (V_Lo);
            Out_Val.Last_Regs (D)  := To_Unbounded_String (V_Hi);
         end;
      end loop;
   end Emit_Unpack_Arr_Desc;

end A95_CG_Expr.Arrays;
