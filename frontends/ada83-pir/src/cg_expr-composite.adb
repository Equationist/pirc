-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

with Ada.Containers.Vectors;
with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;

package body Cg_Expr.Composite is

   -- Scoped overlay for Saved_Type_Discs / Saved_Type_Ranges keyed by component CID_K
   type U32_Dim_Arr is array (1 .. Max_Array_Dims) of Unsigned_32;
   type Bool_Dim_Arr is array (1 .. Max_Array_Dims) of Boolean;
   type SR_Dim_Arr is array (1 .. Max_Array_Dims) of Saved_Range_Info;

   type Comp_Saved_Overlay is record
      RT_C        : TREE := CONST_VOID;
      CID_K       : Unsigned_32 := 0;
      Has_SD      : Boolean := False;
      Has_SD_Save : Boolean := False;
      SD_Key      : Unsigned_32 := 0;
      Prev_SD     : Saved_Disc_Info;
      SR_Cnt      : Natural := 0;
      SR_Keys     : U32_Dim_Arr := (others => 0);
      Has_SR_Save : Bool_Dim_Arr := (others => False);
      Prev_SR     : SR_Dim_Arr;
   end record;

   procedure Push_Comp_Saved_Overlay
     (Ctx   : in out Context;
      CID_K : Unsigned_32;
      CT    : TREE;
      CTI   : Type_Info;
      Ov    : out Comp_Saved_Overlay)
   is
      RT_C : constant TREE := Subst_Resolve_Type (Ctx, CT);
      Tag  : constant String := To_String (Ctx.Gen_Inst_Tag);
      CK_T : constant Unsigned_32 := Inst_Tagged_Key (CID_K, Tag);

      procedure Push_SR (K : Unsigned_32; SR : Saved_Range_Info) is
      begin
         if Ov.SR_Cnt < Max_Array_Dims then
            Ov.SR_Cnt := Ov.SR_Cnt + 1;
            Ov.SR_Keys (Ov.SR_Cnt) := K;
            if Ctx.Saved_Type_Ranges.Contains (K) then
               Ov.Has_SR_Save (Ov.SR_Cnt) := True;
               Ov.Prev_SR (Ov.SR_Cnt) := Ctx.Saved_Type_Ranges.Element (K);
            end if;
            Ctx.Saved_Type_Ranges.Include (K, SR);
         end if;
      end Push_SR;
   begin
      Ov.RT_C  := RT_C;
      Ov.CID_K := CID_K;
      if Is_Void_Tree (RT_C) then
         return;
      end if;
      if Ctx.Saved_Type_Discs.Contains (CK_T) then
         Ov.Has_SD := True;
         Ov.SD_Key := Inst_Tagged_Key (Tree_Key (RT_C), Tag);
         if Ctx.Saved_Type_Discs.Contains (Ov.SD_Key) then
            Ov.Has_SD_Save := True;
            Ov.Prev_SD     := Ctx.Saved_Type_Discs.Element (Ov.SD_Key);
         end if;
         Ctx.Saved_Type_Discs.Include (Ov.SD_Key, Ctx.Saved_Type_Discs.Element (CK_T));
      elsif KIND (RT_C) = DN_CONSTRAINED_ARRAY then
         for D_I in 1 .. Natural'Min (CTI.NDims, Max_Array_Dims) loop
            if not Is_Void_Tree (CTI.Dims (D_I).Idx_Type) then
               declare
                  DK : constant Unsigned_32 := Inst_Tagged_Key (CID_K, Tag & "_cd" & Img (D_I));
                  IK : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (Subst_Resolve_Type (Ctx, CTI.Dims (D_I).Idx_Type)), Tag);
               begin
                  if Ctx.Saved_Var_Acc_Ranges.Contains (DK) then
                     Push_SR (IK, Ctx.Saved_Var_Acc_Ranges.Element (DK));
                  elsif D_I = 1 and then Ctx.Saved_Type_Ranges.Contains (CK_T) then
                     Push_SR (IK, Ctx.Saved_Type_Ranges.Element (CK_T));
                  end if;
               end;
            end if;
         end loop;
      elsif Ctx.Saved_Type_Ranges.Contains (CK_T) then
         Push_SR (Inst_Tagged_Key (Tree_Key (RT_C), Tag), Ctx.Saved_Type_Ranges.Element (CK_T));
      end if;
   end Push_Comp_Saved_Overlay;

   procedure Pop_Comp_Saved_Overlay
     (Ctx : in out Context;
      Ov  : Comp_Saved_Overlay)
   is
   begin
      if Ov.Has_SD then
         if Ov.Has_SD_Save then
            Ctx.Saved_Type_Discs.Include (Ov.SD_Key, Ov.Prev_SD);
         else
            Ctx.Saved_Type_Discs.Exclude (Ov.SD_Key);
         end if;
      end if;
      for I in reverse 1 .. Ov.SR_Cnt loop
         if Ov.Has_SR_Save (I) then
            Ctx.Saved_Type_Ranges.Include (Ov.SR_Keys (I), Ov.Prev_SR (I));
         else
            Ctx.Saved_Type_Ranges.Exclude (Ov.SR_Keys (I));
         end if;
      end loop;
   end Pop_Comp_Saved_Overlay;

   procedure Emit_Alloc_And_Store_Dyn_Arr_Desc
     (Ctx               : in out Context;
      Desc_Ptr          : String;
      Arr_T             : TREE;
      ATI               : Type_Info;
      Firsts            : out Str_Array_4;
      Lasts             : out Str_Array_4;
      Tot64             : out Unbounded_String;
      DataP             : out Unbounded_String;
      Desc_Al           : Natural := 8;
      Check_Base_Bounds : Boolean := True);

   -- Shared initializer for a nested composite component/element (dynamic constrained array,
   -- static constrained array with exact/named bounds, or record with discriminant check).
   procedure Emit_Init_Nested_Comp
     (Ctx               : in out Context;
      Dst_Ptr           : String;
      Comp_T            : TREE;
      CTI               : Type_Info;
      Val_Node          : TREE;
      Comp_Al           : Natural;
      Desc_Al           : Natural;
      Check_Base_Bounds : Boolean := True)
   is
   begin
      if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic then
         declare
            ND_A          : constant Natural := Natural'Max (1, Natural'Min (CTI.NDims, Max_Array_Dims));
            Firsts, Lasts : Str_Array_4;
            Tot64, DataP  : Unbounded_String;
         begin
            Emit_Alloc_And_Store_Dyn_Arr_Desc (Ctx, Dst_Ptr, Comp_T, CTI, Firsts, Lasts, Tot64, DataP,
              Desc_Al => Desc_Al, Check_Base_Bounds => Check_Base_Bounds);
            if not Is_Void_Tree (Val_Node) and then KIND (Val_Node) = DN_AGGREGATE then
               if Is_Named_No_Others_Agg (Val_Node, ND_A) then
                  declare
                     SV   : constant Expr_Val := Emit_Expr (Ctx, Val_Node, Subst_Base_Type (Ctx, Comp_T));
                     SV_W : constant Array_View := Resolve_Array_View (Ctx, SV);
                  begin
                     if Ctx.Enable_Checks then
                        Emit_Exact_Bounds_Check (Ctx, SV_W.Firsts, SV_W.Lasts, Firsts, Lasts, ND_A);
                     end if;
                     Emit_Copy_Composite (Ctx, To_String (DataP), SV, Comp_T);
                  end;
               else
                  Emit_Init_Composite (Ctx, To_String (DataP), Comp_T, Val_Node, Firsts, Lasts, Exact_Bounds => True);
               end if;
            else
               declare
                  Is_Par : constant Boolean := not Is_Void_Tree (Val_Node) and then KIND (Val_Node) = DN_PARENTHESIZED;
                  Eval_T : constant TREE := (if Is_Par then Subst_Base_Type (Ctx, Comp_T) else Comp_T);
                  SV     : constant Expr_Val := Emit_Expr (Ctx, Val_Node, Eval_T);
                  Tgt    : Expr_Val;
               begin
                  Tgt.Kind := EK_Slice; Tgt.Reg := DataP; Tgt.Ada_Type := Comp_T;
                  Tgt.NDims := ND_A; Tgt.First_Regs := Firsts; Tgt.Last_Regs := Lasts;
                  if not Is_Par and then not Is_Void_Tree (Val_Node) and then KIND (Val_Node) = DN_STRING_LITERAL then
                     Emit_Array_Length_Check (Ctx, Tgt, SV, ND_A);
                  elsif Ctx.Enable_Checks then
                     declare
                        SV_W : constant Array_View := Resolve_Array_View (Ctx, SV);
                     begin
                        Emit_Exact_Bounds_Check (Ctx, SV_W.Firsts, SV_W.Lasts, Firsts, Lasts, ND_A);
                     end;
                  end if;
                  Emit_Copy_Composite (Ctx, To_String (DataP), SV, Comp_T);
               end;
            end if;
         end;
      else
         declare
            Need_Exact : constant Boolean :=
              CTI.Kind = TK_Constrained_Array
              and then not Is_Void_Tree (Val_Node)
              and then KIND (Val_Node) not in DN_AGGREGATE | DN_STRING_LITERAL;
         begin
            if CTI.Kind = TK_Constrained_Array
              and then not Is_Void_Tree (Val_Node) and then KIND (Val_Node) = DN_AGGREGATE
              and then Is_Named_No_Others_Agg (Val_Node, Natural'Max (1, Natural'Min (CTI.NDims, Max_Array_Dims)))
            then
               declare
                  ND_S   : constant Natural := Natural'Max (1, Natural'Min (CTI.NDims, Max_Array_Dims));
                  SV     : constant Expr_Val := Emit_Expr (Ctx, Val_Node, Comp_T);
                  SV_W   : constant Array_View := Resolve_Array_View (Ctx, SV);
                  DF, DL : Str_Array_4;
               begin
                  if Ctx.Enable_Checks then
                     for D_I in 1 .. ND_S loop
                        Emit_Index_Bounds (Ctx, CTI.Dims (D_I).Idx_Type, DF (D_I), DL (D_I));
                     end loop;
                     Emit_Exact_Bounds_Check (Ctx, SV_W.Firsts, SV_W.Lasts, DF, DL, ND_S);
                  end if;
                  Emit_Copy_Composite (Ctx, Dst_Ptr, SV, Comp_T, Max_Align => Comp_Al);
               end;
            else
               Emit_Init_Composite (Ctx, Dst_Ptr, Comp_T, Val_Node,
                 Exact_Bounds => Need_Exact or else (not Is_Void_Tree (Val_Node) and then KIND (Val_Node) = DN_AGGREGATE),
                 Max_Align    => Comp_Al);
               if CTI.Kind = TK_Record then
                  Emit_Discriminant_Check (Ctx, Dst_Ptr, Comp_T, Is_Access => False);
               end if;
            end if;
         end;
      end if;
   end Emit_Init_Nested_Comp;

   -- P6-W5.11: Super-null-safe and overflow-safe static constrained array total element count
   procedure Static_Array_Total_Elems
     (TI       : Type_Info;
      Total    : out Integer_64;
      Overflow : out Boolean)
   is
      ND : constant Natural := Natural'Min (TI.NDims, Max_Array_Dims);
   begin
      Total    := 1;
      Overflow := False;
      if ND = 0 then
         Total := 0;
         return;
      end if;
      for D_I in 1 .. ND loop
         if not TI.Dims (D_I).Is_Static then
            Total := 0;
            return;
         end if;
         if TI.Dims (D_I).Last < TI.Dims (D_I).First then
            Total    := 0;
            Overflow := False;
            return;
         end if;
      end loop;
      for D_I in 1 .. ND loop
         declare
            F_U  : constant Unsigned_64 := Unsigned_64'Mod (TI.Dims (D_I).First);
            L_U  : constant Unsigned_64 := Unsigned_64'Mod (TI.Dims (D_I).Last);
            Diff : constant Unsigned_64 := L_U - F_U;
            Len  : Integer_64;
         begin
            if Diff >= Unsigned_64 (Integer_64'Last) then
               Overflow := True;
               Total    := 0;
               return;
            end if;
            Len := Integer_64 (Diff) + 1;
            if Total > Integer_64'Last / Len then
               Overflow := True;
               Total    := 0;
               return;
            end if;
            Total := Total * Len;
         end;
      end loop;
   end Static_Array_Total_Elems;

   -- P6-W5.3 / W5.6 / W5.11: Shared static discrete range resolver (DN_RANGE, DN_DISCRETE_SUBTYPE, DN_RANGE_ATTRIBUTE)
   function Try_Get_Static_Discrete_Range
     (Ctx : in out Context;
      DR  : TREE;
      Lo  : out Integer_64;
      Hi  : out Integer_64) return Boolean
   is
      K : NODE_NAME;
   begin
      Lo := 0;
      Hi := 0;
      if Is_Void_Tree (DR) then
         return False;
      end if;
      K := KIND (DR);
      if K = DN_RANGE then
         declare
            V1 : constant TREE := Safe_SM_Value (D (AS_EXP1, DR));
            V2 : constant TREE := Safe_SM_Value (D (AS_EXP2, DR));
         begin
            if Has_Static_Val (V1) and then Has_Static_Val (V2) then
               Lo := Eval_Int64 (V1);
               Hi := Eval_Int64 (V2);
               return True;
            end if;
         end;
      elsif K = DN_DISCRETE_SUBTYPE then
         declare
            Sub_N : constant TREE := D (AS_SUBTYPE_INDICATION, DR);
            Con_N : constant TREE :=
              (if not Is_Void_Tree (Sub_N) and then KIND (Sub_N) = DN_SUBTYPE_INDICATION
               then D (AS_CONSTRAINT, Sub_N) else CONST_VOID);
            TM    : constant TREE :=
              (if not Is_Void_Tree (Sub_N) and then KIND (Sub_N) = DN_SUBTYPE_INDICATION
               then Get_Name_Defn (D (AS_NAME, Sub_N))
               elsif not Is_Void_Tree (Sub_N) then Get_Name_Defn (Sub_N)
               else CONST_VOID);
            St    : Boolean := False;
         begin
            if not Is_Void_Tree (Con_N) then
               return Try_Get_Static_Discrete_Range (Ctx, Con_N, Lo, Hi);
            end if;
            if not Is_Void_Tree (TM) and then KIND (TM) in CLASS_TYPE_NAME then
               Get_Discrete_Bounds (Subst_Tree (Ctx, D (SM_TYPE_SPEC, TM)), St, Lo, Hi);
               return St;
            end if;
         end;
      elsif K = DN_RANGE_ATTRIBUTE then
         declare
            Pfx     : constant TREE := D (AS_NAME, DR);
            Dim     : Natural := 1;
            Exp     : constant TREE := D (AS_EXP, DR);
            Pfx_Def : constant TREE :=
              (if not Is_Void_Tree (Pfx) and then KIND (Pfx) in DN_USED_NAME_ID | DN_SELECTED | DN_USED_OBJECT_ID
               then Get_Name_Defn (Pfx) else CONST_VOID);
            TS      : TREE := CONST_VOID;
         begin
            if not Is_Void_Tree (Exp) and then Has_Static_Val (Safe_SM_Value (Exp)) then
               Dim := Natural (Eval_Int64 (Safe_SM_Value (Exp)));
            end if;
            if not Is_Void_Tree (Pfx_Def) and then KIND (Pfx_Def) in CLASS_TYPE_NAME then
               TS := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Pfx_Def));
            elsif not Is_Void_Tree (Pfx) and then KIND (Pfx) in CLASS_EXP then
               TS := Subst_Tree (Ctx, D (SM_EXP_TYPE, Pfx));
            end if;
            if not Is_Void_Tree (TS) then
               declare
                  TI : constant Type_Info := Get_Type_Info (Ctx, TS);
               begin
                  if TI.Kind = TK_Constrained_Array and then Dim >= 1 and then Dim <= TI.NDims
                    and then TI.Dims (Dim).Is_Static
                  then
                     Lo := TI.Dims (Dim).First;
                     Hi := TI.Dims (Dim).Last;
                     return True;
                  end if;
               end;
            end if;
         end;
      end if;
      return False;
   end Try_Get_Static_Discrete_Range;

   -- P6-W5.8: Single canonical check for embedded dynamic constrained arrays (using Subst_Base_Type!)
   function Type_Has_Dyn_Arr
     (Ctx   : in out Context;
      T     : TREE;
      Depth : Natural := 0) return Boolean
   is
      TI : Type_Info;
      BT : TREE;

      function CL_Has_Dyn (CL : TREE) return Boolean is
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
            return False;
         end if;
         if not Is_Void_Tree (D (AS_DECL_S, CL)) then
            declare
               DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
               DN : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, DN);
                  if KIND (DN) = DN_VARIABLE_DECL then
                     declare
                        NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DN));
                        CID : TREE;
                     begin
                        while not IS_EMPTY (NS) loop
                           POP (NS, CID);
                           if Type_Has_Dyn_Arr (Ctx, Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID)), Depth + 1) then
                              return True;
                           end if;
                        end loop;
                     end;
                  end if;
               end loop;
            end;
         end if;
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
                  while not IS_EMPTY (VL) loop
                     POP (VL, VN);
                     if KIND (VN) = DN_VARIANT and then CL_Has_Dyn (D (AS_COMP_LIST, VN)) then
                        return True;
                     end if;
                  end loop;
               end;
            end if;
         end;
         return False;
      end CL_Has_Dyn;
   begin
      if Depth > 16 or else Is_Void_Tree (T) then
         return False;
      end if;
      TI := Get_Type_Info (Ctx, T);
      if TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic then
         return True;
      elsif TI.Kind = TK_Constrained_Array then
         return Type_Has_Dyn_Arr (Ctx, TI.Elem_Type, Depth + 1);
      elsif TI.Kind = TK_Record then
         BT := Subst_Base_Type (Ctx, T);
         if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
            return CL_Has_Dyn (D (SM_COMP_LIST, BT));
         end if;
      end if;
      return False;
   end Type_Has_Dyn_Arr;

   -- Shared dynamic constrained array descriptor allocator + bounds check + descriptor store
   procedure Emit_Alloc_And_Store_Dyn_Arr_Desc
     (Ctx               : in out Context;
      Desc_Ptr          : String;
      Arr_T             : TREE;
      ATI               : Type_Info;
      Firsts            : out Str_Array_4;
      Lasts             : out Str_Array_4;
      Tot64             : out Unbounded_String;
      DataP             : out Unbounded_String;
      Desc_Al           : Natural := 8;
      Check_Base_Bounds : Boolean := True)
   is
      ETI  : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
      EAl  : constant Natural := Elem_Storage_Align (ETI);
      ESz  : constant Natural := Elem_Storage_Size (ETI);
      ND_A : constant Natural := Natural'Max (1, Natural'Min (ATI.NDims, Max_Array_Dims));
      Byt  : Unbounded_String;
   begin
      for D_I in 1 .. ND_A loop
         Emit_Index_Bounds (Ctx, ATI.Dims (D_I).Idx_Type, Firsts (D_I), Lasts (D_I));
         if Check_Base_Bounds and then Ctx.Enable_Checks then
            declare
               BA  : constant TREE := Subst_Base_Type (Ctx, Arr_T);
               BTI : constant Type_Info :=
                 (if not Is_Void_Tree (BA) and then KIND (BA) = DN_ARRAY then Get_Type_Info (Ctx, BA) else ATI);
            begin
               if D_I <= BTI.NDims and then not Is_Void_Tree (BTI.Dims (D_I).Idx_Type) then
                  Emit_Non_Null_Index_Check (Ctx, To_String (Firsts (D_I)), To_String (Lasts (D_I)), BTI.Dims (D_I).Idx_Type);
               end if;
            end;
         end if;
      end loop;
      Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND_A, ESz, Tot64, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
      Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "da"), "ptr", DataP);
      Emit_Store_Arr_Desc (Ctx, Desc_Ptr, To_String (DataP), Firsts, Lasts, ND_A, Align => Natural'Max (1, Natural'Min (8, Desc_Al)));
   end Emit_Alloc_And_Store_Dyn_Arr_Desc;

   procedure Emit_Deep_Copy_Elem_At
     (Ctx       : in out Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Max_Align : Natural := 8)
   is
      CTI_Top : constant Type_Info := Get_Type_Info (Ctx, Elem_Type);

      procedure Clone_Dyn_Arr (Arr_Desc_Ptr : String; Arr_T : TREE; ATI : Type_Info; Desc_Al : Natural) is
         ETI   : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
         Is_DE : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
         EAl   : constant Natural := Elem_Storage_Align (ETI);
         ESz   : constant Natural := Elem_Storage_Size (ETI);
         ND_A  : constant Natural := Natural'Max (1, Natural'Min (ATI.NDims, Max_Array_Dims));
         Orig  : Expr_Val;
         Tot64 : Unbounded_String;
         Byt   : Unbounded_String;
         NewP  : Unbounded_String;
         P0    : constant String := Next_Reg (Ctx.E, "dcp0");
         DAl   : constant Natural := Natural'Max (1, Natural'Min (8, Desc_Al));
      begin
         Emit_Unpack_Arr_Desc (Ctx, Arr_Desc_Ptr, Arr_T, Orig, Align => DAl);
         Emit_Array_Byte_Size_I64 (Ctx, Orig.First_Regs, Orig.Last_Regs, ND_A, ESz, Tot64, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
         Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "dc"), "ptr", NewP);
         Emit_Inst (Ctx.E, "memcpy " & To_String (NewP) & ", " & To_String (Orig.Reg) & ", " & To_String (Byt) & ", align " & Img (EAl));
         Emit_Inst (Ctx.E, P0 & " = field_ptr @__ada_arr_desc, " & Arr_Desc_Ptr & ", 0");
         Emit_Inst (Ctx.E, "store.ptr " & To_String (NewP) & ", " & P0 & ", align " & Img (DAl));
         if Is_DE or else Type_Has_Dyn_Arr (Ctx, ATI.Elem_Type) then
            declare
               Zero64 : constant String := Next_Reg (Ctx.E, "dca0");
               L_H    : constant String := Next_Label (Ctx.E, "dcah");
               L_B    : constant String := Next_Label (Ctx.E, "dcab");
               L_E    : constant String := Next_Label (Ctx.E, "dcae");
               IR     : constant String := Next_Reg (Ctx.E, "dcai");
               Cmp_R  : constant String := Next_Reg (Ctx.E, "dcac");
               Off_R  : constant String := Next_Reg (Ctx.E, "dcao");
               EP_R   : constant String := Next_Reg (Ctx.E, "dcap");
               Nxt_R  : constant String := Next_Reg (Ctx.E, "dcan");
            begin
               Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
               Emit_Term (Ctx.E, "jmp " & L_H & "(" & Zero64 & ")");
               Emit_Label (Ctx.E, L_H, IR & ": i64");
               Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & IR & ", " & To_String (Tot64));
               Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_B & ", " & L_E);
               Emit_Label (Ctx.E, L_B);
               Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & IR & ", " & Img (ESz));
               Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & To_String (NewP) & ", " & Off_R & " [inbounds]");
               Emit_Deep_Copy_Elem_At (Ctx, EP_R, ATI.Elem_Type, Max_Align => (if Is_DE then 8 else EAl));
               Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & IR & ", 1");
               Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt_R & ")");
               Emit_Label (Ctx.E, L_E);
            end;
         end if;
      end Clone_Dyn_Arr;

      procedure Walk_Rec_CL (Rec_P : String; Rec_Pir : String; Rec_T : TREE; CL : TREE; Cur_Al : Natural) is
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
            return;
         end if;
         if not Is_Void_Tree (D (AS_DECL_S, CL)) then
            declare
               DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
               DN : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, DN);
                  if KIND (DN) = DN_VARIABLE_DECL then
                     declare
                        NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DN));
                        CID : TREE;
                     begin
                        while not IS_EMPTY (NS) loop
                           POP (NS, CID);
                           declare
                              CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                              CK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Canonical_Def (CID));
                           begin
                              if Ctx.Fields.Contains (CK) and then Type_Has_Dyn_Arr (Ctx, CT) then
                                 declare
                                    FE : constant Field_Entry := Ctx.Fields.Element (CK);
                                    FP : constant String := Emit_Field_Addr (Ctx, Rec_P, Rec_Pir, FE, "dcfp");
                                    FA : constant Natural := Natural'Max (1, Natural'Min (Cur_Al, (if FE.Has_Explicit_Offset then 1 else 8)));
                                 begin
                                    Emit_Deep_Copy_Elem_At (Ctx, FP, CT, Max_Align => FA);
                                 end;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end loop;
            end;
         end if;
         declare
            VP : constant TREE := D (AS_VARIANT_PART, CL);
         begin
            if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
              and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
            then
               declare
                  D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
                  DK    : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, D_Def);
               begin
                  if Ctx.Fields.Contains (DK) then
                     declare
                        DFE   : constant Field_Entry := Ctx.Fields.Element (DK);
                        DT_A  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
                        DTI_D : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                        D64   : constant String := Emit_Load_Field_I64 (Ctx, Rec_P, Rec_Pir, DFE, DT_A, DTI_D, Max_Align => Cur_Al);
                        procedure Handle_Var (C : in out Context; VCL : TREE) is
                        begin
                           Walk_Rec_CL (Rec_P, Rec_Pir, Rec_T, VCL, Cur_Al);
                        end Handle_Var;
                        procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                     begin
                        Dispatch_V (Ctx, VP, D64, DT_A, "dcv");
                     end;
                  end if;
               end;
            end if;
         end;
      end Walk_Rec_CL;

      procedure Emit_Deep_Copy_Array_Loop
        (Base_Ptr  : String;
         Count_I64 : String;
         Elem_T    : TREE;
         Elem_Sz   : Natural;
         El_Al     : Natural;
         Pfx       : String)
      is
         Zero64 : constant String := Next_Reg (Ctx.E, Pfx & "0");
         L_Hdr  : constant String := Next_Label (Ctx.E, Pfx & "h");
         L_Body : constant String := Next_Label (Ctx.E, Pfx & "b");
         L_End  : constant String := Next_Label (Ctx.E, Pfx & "e");
         Idx_R  : constant String := Next_Reg (Ctx.E, Pfx & "i");
         Cmp_R  : constant String := Next_Reg (Ctx.E, Pfx & "c");
         Off_R  : constant String := Next_Reg (Ctx.E, Pfx & "o");
         EP_R   : constant String := Next_Reg (Ctx.E, Pfx & "ep");
         Nxt_R  : constant String := Next_Reg (Ctx.E, Pfx & "n");
      begin
         Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
         Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Zero64 & ")");
         Emit_Label (Ctx.E, L_Hdr, Idx_R & ": i64");
         Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & Idx_R & ", " & Count_I64);
         Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_Body & ", " & L_End);
         Emit_Label (Ctx.E, L_Body);
         Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & Idx_R & ", " & Img (Elem_Sz));
         Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & Base_Ptr & ", " & Off_R & " [inbounds]");
         Emit_Deep_Copy_Elem_At (Ctx, EP_R, Elem_T, Max_Align => El_Al);
         Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & Idx_R & ", 1");
         Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Nxt_R & ")");
         Emit_Label (Ctx.E, L_End);
      end Emit_Deep_Copy_Array_Loop;
   begin
      if CTI_Top.Kind = TK_Constrained_Array and then CTI_Top.Is_Dynamic then
         Clone_Dyn_Arr (Elem_Ptr, Elem_Type, CTI_Top, Max_Align);
      elsif CTI_Top.Kind = TK_Record then
         declare
            BT : constant TREE := Subst_Base_Type (Ctx, Elem_Type);
         begin
            if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
               Walk_Rec_CL (Elem_Ptr, To_String (CTI_Top.Pir_Type), Elem_Type, D (SM_COMP_LIST, BT), Max_Align);
            end if;
         end;
      elsif CTI_Top.Kind = TK_Constrained_Array and then not CTI_Top.Is_Dynamic then
         declare
            ETI : constant Type_Info := Get_Type_Info (Ctx, CTI_Top.Elem_Type);
            ESz : constant Natural := Elem_Storage_Size (ETI);
            Total_Elems : Integer_64;
            Ovf         : Boolean;
         begin
            Static_Array_Total_Elems (CTI_Top, Total_Elems, Ovf);
            if not Ovf and then Total_Elems > 0 then
               declare
                  El_Al : constant Natural :=
                    (if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then Max_Align
                     else Natural'Max (1, Natural'Min (Max_Align, Natural'Max (1, ETI.Align))));
               begin
                  Emit_Deep_Copy_Array_Loop (Elem_Ptr, Img (Long_Long_Integer (Total_Elems)), CTI_Top.Elem_Type, ESz, El_Al, "dc");
               end;
            end if;
         end;
      end if;
   end Emit_Deep_Copy_Elem_At;

   -- =========================================================================
   -- Deep Serialization for Sequential_IO & Direct_IO (LRM 14.2.2, 14.2.4)
   -- =========================================================================

   procedure Emit_Bio_Seq_Deep_Dyn_Arrays
     (Ctx       : in out Context;
      File_Ptr  : String;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Is_Write  : Boolean;
      Max_Align : Natural := 8)
   is
      CTI_Top : constant Type_Info := Get_Type_Info (Ctx, Elem_Type);

      procedure Handle_Dyn_Arr (Arr_Desc_Ptr : String; Arr_T : TREE; ATI : Type_Info; Desc_Al : Natural) is
         ETI      : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
         Is_DE    : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
         EAl      : constant Natural := Elem_Storage_Align (ETI);
         ESz      : constant Natural := Elem_Storage_Size (ETI);
         ND_A     : constant Natural := Natural'Max (1, Natural'Min (ATI.NDims, Max_Array_Dims));
         DAl      : constant Natural := Natural'Max (1, Natural'Min (8, Desc_Al));
         Bnd_Ptr  : constant String := Next_Reg (Ctx.E, "bsbp");
         Bnd_Sz   : constant String := Img (Long_Long_Integer (ND_A * 16));
         Desc_V   : Expr_Val;
         Tot64    : Unbounded_String;
         Byt      : Unbounded_String;
         DataP    : Unbounded_String;
         Dummy    : Unbounded_String;
      begin
         Emit_Inst (Ctx.E, Bnd_Ptr & " = ptr_add.i64 " & Arr_Desc_Ptr & ", 8 [inbounds]");
         if Is_Write then
            Emit_Unpack_Arr_Desc (Ctx, Arr_Desc_Ptr, Arr_T, Desc_V, Align => DAl);
            Emit_Array_Byte_Size_I64 (Ctx, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Tot64, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
            Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write", File_Ptr & ", " & Bnd_Ptr & ", " & Bnd_Sz, "", Dummy);
            Emit_Call_Or_Invoke (Ctx, "@__ada_seq_write_framed",
              File_Ptr & ", " & To_String (Desc_V.Reg) & ", " & To_String (Byt), "", Dummy);
            DataP := Desc_V.Reg;
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read", File_Ptr & ", " & Bnd_Ptr & ", " & Bnd_Sz, "", Dummy);
            Emit_Unpack_Arr_Desc (Ctx, Arr_Desc_Ptr, Arr_T, Desc_V, Align => DAl);
            Emit_Array_Byte_Size_I64 (Ctx, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Tot64, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
            Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "bs"), "ptr", DataP);
            Emit_Call_Or_Invoke (Ctx, "@__ada_seq_read_framed",
              File_Ptr & ", " & To_String (DataP) & ", " & To_String (Byt), "", Dummy);
            declare
               P0 : constant String := Next_Reg (Ctx.E, "bsp0");
            begin
               Emit_Inst (Ctx.E, P0 & " = field_ptr @__ada_arr_desc, " & Arr_Desc_Ptr & ", 0");
               Emit_Inst (Ctx.E, "store.ptr " & To_String (DataP) & ", " & P0 & ", align " & Img (DAl));
            end;
         end if;
         if Is_DE or else Type_Has_Dyn_Arr (Ctx, ATI.Elem_Type) then
            declare
               Zero64 : constant String := Next_Reg (Ctx.E, "bsa0");
               L_H    : constant String := Next_Label (Ctx.E, "bsah");
               L_B    : constant String := Next_Label (Ctx.E, "bsab");
               L_E    : constant String := Next_Label (Ctx.E, "bsae");
               IR     : constant String := Next_Reg (Ctx.E, "bsai");
               Cmp_R  : constant String := Next_Reg (Ctx.E, "bsac");
               Off_R  : constant String := Next_Reg (Ctx.E, "bsao");
               EP_R   : constant String := Next_Reg (Ctx.E, "bsap");
               Nxt_R  : constant String := Next_Reg (Ctx.E, "bsan");
            begin
               Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
               Emit_Term (Ctx.E, "jmp " & L_H & "(" & Zero64 & ")");
               Emit_Label (Ctx.E, L_H, IR & ": i64");
               Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & IR & ", " & To_String (Tot64));
               Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_B & ", " & L_E);
               Emit_Label (Ctx.E, L_B);
               Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & IR & ", " & Img (ESz));
               Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & To_String (DataP) & ", " & Off_R & " [inbounds]");
               Emit_Bio_Seq_Deep_Dyn_Arrays (Ctx, File_Ptr, EP_R, ATI.Elem_Type, Is_Write,
                 Max_Align => (if Is_DE then 8 else EAl));
               Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & IR & ", 1");
               Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt_R & ")");
               Emit_Label (Ctx.E, L_E);
            end;
         end if;
      end Handle_Dyn_Arr;

      procedure Walk_Rec_CL (Rec_P : String; Rec_Pir : String; Rec_T : TREE; CL : TREE; Cur_Al : Natural) is
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
            return;
         end if;
         if not Is_Void_Tree (D (AS_DECL_S, CL)) then
            declare
               DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
               DN : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, DN);
                  if KIND (DN) = DN_VARIABLE_DECL then
                     declare
                        NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DN));
                        CID : TREE;
                     begin
                        while not IS_EMPTY (NS) loop
                           POP (NS, CID);
                           declare
                              CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                              CK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Canonical_Def (CID));
                           begin
                              if Ctx.Fields.Contains (CK) and then Type_Has_Dyn_Arr (Ctx, CT) then
                                 declare
                                    FE : constant Field_Entry := Ctx.Fields.Element (CK);
                                    FP : constant String := Emit_Field_Addr (Ctx, Rec_P, Rec_Pir, FE, "bsfp");
                                    FA : constant Natural := Natural'Max (1, Natural'Min (Cur_Al, (if FE.Has_Explicit_Offset then 1 else 8)));
                                 begin
                                    Emit_Bio_Seq_Deep_Dyn_Arrays (Ctx, File_Ptr, FP, CT, Is_Write, Max_Align => FA);
                                 end;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end loop;
            end;
         end if;
         declare
            VP : constant TREE := D (AS_VARIANT_PART, CL);
         begin
            if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
              and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
            then
               declare
                  D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
                  DK    : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, D_Def);
               begin
                  if Ctx.Fields.Contains (DK) then
                     declare
                        DFE   : constant Field_Entry := Ctx.Fields.Element (DK);
                        DT_A  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
                        DTI_D : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                        D64   : constant String := Emit_Load_Field_I64 (Ctx, Rec_P, Rec_Pir, DFE, DT_A, DTI_D, Max_Align => Cur_Al);
                        procedure Handle_Var (C : in out Context; VCL : TREE) is
                        begin
                           Walk_Rec_CL (Rec_P, Rec_Pir, Rec_T, VCL, Cur_Al);
                        end Handle_Var;
                        procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                     begin
                        Dispatch_V (Ctx, VP, D64, DT_A, "bsv");
                     end;
                  end if;
               end;
            end if;
         end;
      end Walk_Rec_CL;
   begin
      if CTI_Top.Kind = TK_Constrained_Array and then CTI_Top.Is_Dynamic then
         Handle_Dyn_Arr (Elem_Ptr, Elem_Type, CTI_Top, Max_Align);
      elsif CTI_Top.Kind = TK_Record then
         declare
            BT : constant TREE := Subst_Base_Type (Ctx, Elem_Type);
         begin
            if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
               Walk_Rec_CL (Elem_Ptr, To_String (CTI_Top.Pir_Type), Elem_Type, D (SM_COMP_LIST, BT), Max_Align);
            end if;
         end;
      elsif CTI_Top.Kind = TK_Constrained_Array and then not CTI_Top.Is_Dynamic then
         declare
            ETI : constant Type_Info := Get_Type_Info (Ctx, CTI_Top.Elem_Type);
            ESz : constant Natural := Elem_Storage_Size (ETI);
            Total_Elems : Integer_64;
            Ovf         : Boolean;
         begin
            Static_Array_Total_Elems (CTI_Top, Total_Elems, Ovf);
            if not Ovf and then Total_Elems > 0 then
               declare
                  El_Al  : constant Natural :=
                    (if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then Max_Align
                     else Natural'Max (1, Natural'Min (Max_Align, Natural'Max (1, ETI.Align))));
                  Zero64 : constant String := Next_Reg (Ctx.E, "bsf0");
                  L_H    : constant String := Next_Label (Ctx.E, "bsfh");
                  L_B    : constant String := Next_Label (Ctx.E, "bsfb");
                  L_E    : constant String := Next_Label (Ctx.E, "bsfe");
                  IR     : constant String := Next_Reg (Ctx.E, "bsfi");
                  Cmp_R  : constant String := Next_Reg (Ctx.E, "bsfc");
                  Off_R  : constant String := Next_Reg (Ctx.E, "bsfo");
                  EP_R   : constant String := Next_Reg (Ctx.E, "bsfp");
                  Nxt_R  : constant String := Next_Reg (Ctx.E, "bsfn");
               begin
                  Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Zero64 & ")");
                  Emit_Label (Ctx.E, L_H, IR & ": i64");
                  Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & IR & ", " & Img (Long_Long_Integer (Total_Elems)));
                  Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_B & ", " & L_E);
                  Emit_Label (Ctx.E, L_B);
                  Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & IR & ", " & Img (ESz));
                  Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & Elem_Ptr & ", " & Off_R & " [inbounds]");
                  Emit_Bio_Seq_Deep_Dyn_Arrays (Ctx, File_Ptr, EP_R, CTI_Top.Elem_Type, Is_Write, Max_Align => El_Al);
                  Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & IR & ", 1");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt_R & ")");
                  Emit_Label (Ctx.E, L_E);
               end;
            end if;
         end;
      end if;
   end Emit_Bio_Seq_Deep_Dyn_Arrays;

   procedure Compute_Bio_Flat_Max_Extra
     (Ctx           : in out Context;
      Elem_Type     : TREE;
      Max_Extra     : out Integer_64;
      Is_Static_Max : out Boolean;
      Is_Unbounded  : out Boolean)
   is
      Max_Cap : constant Integer_64 := 16 * 1024 * 1024;
      type Disc_Bound_Entry is record
         Key : Unsigned_32 := 0;
         Lo  : Integer_64 := 0;
         Hi  : Integer_64 := 0;
      end record;
      type Disc_Bound_Arr is array (1 .. 32) of Disc_Bound_Entry;

      procedure Try_Expr_Bounds
        (E       : TREE;
         Discs   : Disc_Bound_Arr;
         N_Discs : Natural;
         Lo      : out Integer_64;
         Hi      : out Integer_64;
         Ok      : out Boolean)
      is
         N : TREE := E;
      begin
         Lo := 0;
         Hi := 0;
         Ok := False;
         while not Is_Void_Tree (N) and then KIND (N) = DN_PARENTHESIZED loop
            N := D (AS_EXP, N);
         end loop;
         if Is_Void_Tree (N) then
            return;
         end if;
         if Has_Static_Val (Safe_SM_Value (N)) then
            declare
               V   : Integer_64;
               Ovf : Boolean;
            begin
               Eval_Int64_Checked (Safe_SM_Value (N), V, Ovf);
               if not Ovf then
                  Lo := V;
                  Hi := V;
                  Ok := True;
               end if;
            end;
            return;
         end if;
         if KIND (N) = DN_USED_OBJECT_ID then
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, N)));
               DK  : constant Unsigned_32 := Tree_Key (Def);
            begin
               for I in 1 .. N_Discs loop
                  if Discs (I).Key = DK then
                     Lo := Discs (I).Lo;
                     Hi := Discs (I).Hi;
                     Ok := True;
                     return;
                  end if;
               end loop;
               if not Is_Void_Tree (Def) and then KIND (Def) = DN_CONSTANT_ID then
                  declare
                     IE : constant TREE := D (SM_INIT_EXP, Def);
                  begin
                     if not Is_Void_Tree (IE) and then Has_Static_Val (Safe_SM_Value (IE)) then
                        declare
                           V   : Integer_64;
                           Ovf : Boolean;
                        begin
                           Eval_Int64_Checked (Safe_SM_Value (IE), V, Ovf);
                           if not Ovf then
                              Lo := V;
                              Hi := V;
                              Ok := True;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end if;
      end Try_Expr_Bounds;

      procedure Walk_Type
        (Ty      : TREE;
         Discs   : Disc_Bound_Arr;
         N_Discs : Natural;
         Extra   : out Integer_64;
         Stat_Ok : out Boolean;
         Unb     : out Boolean)
      is
         CTI : constant Type_Info := Get_Type_Info (Ctx, Ty);

         procedure Walk_Rec_CL
           (CL      : TREE;
            R_Discs : Disc_Bound_Arr;
            RN_D    : Natural;
            CL_Ext  : out Integer_64;
            CL_Stat : out Boolean;
            CL_Unb  : out Boolean)
         is
         begin
            CL_Ext  := 0;
            CL_Stat := True;
            CL_Unb  := False;
            if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
               return;
            end if;
            if not Is_Void_Tree (D (AS_DECL_S, CL)) then
               declare
                  DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
                  DN : TREE;
               begin
                  while not IS_EMPTY (DL) loop
                     POP (DL, DN);
                     if KIND (DN) = DN_VARIABLE_DECL then
                        declare
                           NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DN));
                           CID : TREE;
                        begin
                           while not IS_EMPTY (NS) loop
                              POP (NS, CID);
                              declare
                                 CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                              begin
                                 if Type_Has_Dyn_Arr (Ctx, CT) then
                                    declare
                                       CE : Integer_64;
                                       CS, CU : Boolean;
                                    begin
                                       Walk_Type (CT, R_Discs, RN_D, CE, CS, CU);
                                       if CU then
                                          CL_Unb := True;
                                          return;
                                       elsif not CS then
                                          CL_Stat := False;
                                          return;
                                       elsif CE > Max_Cap - CL_Ext then
                                          CL_Unb := True;
                                          return;
                                       else
                                          CL_Ext := CL_Ext + CE;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;
                  end loop;
               end;
            end if;
            declare
               VP : constant TREE := D (AS_VARIANT_PART, CL);
            begin
               if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
                 and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
               then
                  declare
                     VL    : SEQ_TYPE := LIST (D (AS_VARIANT_S, VP));
                     VNode : TREE;
                     VMax  : Integer_64 := 0;
                  begin
                     while not IS_EMPTY (VL) loop
                        POP (VL, VNode);
                        if KIND (VNode) = DN_VARIANT then
                           declare
                              VE : Integer_64;
                              VS, VU : Boolean;
                           begin
                              Walk_Rec_CL (D (AS_COMP_LIST, VNode), R_Discs, RN_D, VE, VS, VU);
                              if VU then
                                 CL_Unb := True;
                                 return;
                              elsif not VS then
                                 CL_Stat := False;
                                 return;
                              elsif VE > VMax then
                                 VMax := VE;
                              end if;
                           end;
                        end if;
                     end loop;
                     if VMax > Max_Cap - CL_Ext then
                        CL_Unb := True;
                        return;
                     end if;
                     CL_Ext := CL_Ext + VMax;
                  end;
               end if;
            end;
         end Walk_Rec_CL;
      begin
         Extra   := 0;
         Stat_Ok := True;
         Unb     := False;
         if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic then
            declare
               ETI       : constant Type_Info := Get_Type_Info (Ctx, CTI.Elem_Type);
               Is_DE     : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
               ESz       : constant Integer_64 := Integer_64 (Elem_Storage_Size (ETI));
               ND_A      : constant Natural := Natural'Max (1, Natural'Min (CTI.NDims, Max_Array_Dims));
               Tot_Max   : Integer_64 := 1;
               El_Extra  : Integer_64 := 0;
               El_Stat   : Boolean := True;
               El_Unb    : Boolean := False;
               Per_El    : Integer_64;
               Bnd_Bytes : constant Integer_64 := Integer_64 (ND_A) * 16;
            begin
               for D_I in 1 .. ND_A loop
                  declare
                     Dim_Len : Integer_64 := 0;
                  begin
                     if CTI.Dims (D_I).Is_Static then
                        if CTI.Dims (D_I).Last >= CTI.Dims (D_I).First then
                           if CTI.Dims (D_I).First < 0 and then CTI.Dims (D_I).Last > Integer_64'Last + CTI.Dims (D_I).First then
                              Unb := True;
                              return;
                           end if;
                           declare
                              Diff : constant Integer_64 := CTI.Dims (D_I).Last - CTI.Dims (D_I).First;
                           begin
                              if Diff >= Max_Cap then
                                 Unb := True;
                                 return;
                              end if;
                              Dim_Len := Diff + 1;
                           end;
                        end if;
                     else
                        declare
                           IT   : constant TREE := Subst_Resolve_Type (Ctx, CTI.Dims (D_I).Idx_Type);
                           St   : Boolean := False;
                           F_V, L_V : Integer_64 := 0;
                        begin
                           Get_Discrete_Bounds (IT, St, F_V, L_V);
                           if St then
                              if L_V >= F_V then
                                 if F_V < 0 and then L_V > Integer_64'Last + F_V then
                                    Unb := True;
                                    return;
                                 end if;
                                 declare
                                    Diff : constant Integer_64 := L_V - F_V;
                                 begin
                                    if Diff >= Max_Cap then
                                       Unb := True;
                                       return;
                                    end if;
                                    Dim_Len := Diff + 1;
                                 end;
                              end if;
                           elsif not Is_Void_Tree (IT) and then KIND (IT) in DN_INTEGER | DN_ENUMERATION
                             and then not Is_Void_Tree (D (SM_RANGE, IT)) and then KIND (D (SM_RANGE, IT)) = DN_RANGE
                           then
                              declare
                                 Rng : constant TREE := D (SM_RANGE, IT);
                                 FLo, FHi, LLo, LHi : Integer_64;
                                 FOk, LOk : Boolean;
                              begin
                                 Try_Expr_Bounds (D (AS_EXP1, Rng), Discs, N_Discs, FLo, FHi, FOk);
                                 Try_Expr_Bounds (D (AS_EXP2, Rng), Discs, N_Discs, LLo, LHi, LOk);
                                 if not (FOk and then LOk) then
                                    Stat_Ok := False;
                                    return;
                                 end if;
                                 if LHi >= FLo then
                                    if FLo < 0 and then LHi > Integer_64'Last + FLo then
                                       Unb := True;
                                       return;
                                    end if;
                                    declare
                                       Diff : constant Integer_64 := LHi - FLo;
                                    begin
                                       if Diff >= Max_Cap then
                                          Unb := True;
                                          return;
                                       end if;
                                       Dim_Len := Diff + 1;
                                    end;
                                 end if;
                              end;
                           else
                              Stat_Ok := False;
                              return;
                           end if;
                        end;
                     end if;
                     if Dim_Len = 0 then
                        Tot_Max := 0;
                     elsif Tot_Max > 0 then
                        if Dim_Len > Max_Cap / Tot_Max then
                           Unb := True;
                           return;
                        end if;
                        Tot_Max := Tot_Max * Dim_Len;
                     end if;
                  end;
               end loop;
               if Is_DE or else Type_Has_Dyn_Arr (Ctx, CTI.Elem_Type) then
                  Walk_Type (CTI.Elem_Type, Discs, N_Discs, El_Extra, El_Stat, El_Unb);
                  if El_Unb then
                     Unb := True;
                     return;
                  elsif not El_Stat then
                     Stat_Ok := False;
                     return;
                  end if;
               end if;
               if El_Extra > Max_Cap - ESz then
                  Unb := True;
                  return;
               end if;
               Per_El := ESz + El_Extra;
               if Tot_Max > 0 and then Per_El > 0 and then Tot_Max > (Max_Cap - Bnd_Bytes) / Per_El then
                  Unb := True;
                  return;
               end if;
               Extra := Bnd_Bytes + Tot_Max * Per_El;
            end;
         elsif CTI.Kind = TK_Record then
            declare
               RT : constant TREE := Subst_Resolve_Type (Ctx, Ty);
               BT : constant TREE := Subst_Base_Type (Ctx, Ty);
               Sub_Discs : Disc_Bound_Arr;
               N_Sub     : Natural := 0;
            begin
               if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
                  if not Is_Void_Tree (D (SM_DISCRIMINANT_S, BT)) then
                     declare
                        Is_Con : constant Boolean := not Is_Void_Tree (RT) and then KIND (RT) = DN_CONSTRAINED_RECORD;
                        DL : SEQ_TYPE := LIST (D (SM_DISCRIMINANT_S, BT));
                        CL : SEQ_TYPE :=
                          (if Is_Con and then not Is_Void_Tree (D (SM_NORMALIZED_DSCRMT_S, RT))
                           then LIST (D (SM_NORMALIZED_DSCRMT_S, RT)) else MAKE);
                        DD, CE : TREE;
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
                                    CE := CONST_VOID;
                                    if Is_Con and then not IS_EMPTY (CL) then
                                       POP (CL, CE);
                                    end if;
                                    if N_Sub < Sub_Discs'Last then
                                       declare
                                          DLo, DHi : Integer_64 := 0;
                                          DOk      : Boolean := False;
                                       begin
                                          if Is_Con and then not Is_Void_Tree (CE) then
                                             Try_Expr_Bounds (CE, Discs, N_Discs, DLo, DHi, DOk);
                                          else
                                             declare
                                                DT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, DID));
                                             begin
                                                Get_Discrete_Bounds (DT, DOk, DLo, DHi);
                                             end;
                                          end if;
                                          if DOk then
                                             N_Sub := N_Sub + 1;
                                             Sub_Discs (N_Sub) := (Key => Tree_Key (Canonical_Def (DID)), Lo => DLo, Hi => DHi);
                                          end if;
                                       end;
                                    end if;
                                 end loop;
                              end;
                           end if;
                        end loop;
                     end;
                  end if;
                  Walk_Rec_CL (D (SM_COMP_LIST, BT), Sub_Discs, N_Sub, Extra, Stat_Ok, Unb);
               end if;
            end;
         elsif CTI.Kind = TK_Constrained_Array and then not CTI.Is_Dynamic then
            declare
               Total_Elems : Integer_64;
               Ovf         : Boolean;
            begin
               Static_Array_Total_Elems (CTI, Total_Elems, Ovf);
               if Ovf then
                  Unb := True;
                  return;
               end if;
               if Total_Elems > 0 and then Type_Has_Dyn_Arr (Ctx, CTI.Elem_Type) then
                  declare
                     El_E : Integer_64;
                     El_S, El_U : Boolean;
                  begin
                     Walk_Type (CTI.Elem_Type, Discs, N_Discs, El_E, El_S, El_U);
                     if El_U then
                        Unb := True;
                        return;
                     elsif not El_S then
                        Stat_Ok := False;
                        return;
                     elsif El_E > 0 and then Total_Elems > Max_Cap / El_E then
                        Unb := True;
                        return;
                     else
                        Extra := Total_Elems * El_E;
                     end if;
                  end;
               end if;
            end;
         end if;
      end Walk_Type;

      Empty_Discs : Disc_Bound_Arr;
   begin
      Walk_Type (Elem_Type, Empty_Discs, 0, Max_Extra, Is_Static_Max, Is_Unbounded);
   end Compute_Bio_Flat_Max_Extra;

   procedure Emit_Bio_Flat_Dyn_Size
     (Ctx       : in out Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Acc_Ptr   : String;
      Max_Align : Natural := 8)
   is
      CTI_Top : constant Type_Info := Get_Type_Info (Ctx, Elem_Type);

      procedure Add_Acc (Delta_Reg : String) is
         OldV : constant String := Next_Reg (Ctx.E, "bfso");
         NewV : constant String := Next_Reg (Ctx.E, "bfsn");
      begin
         Emit_Inst (Ctx.E, OldV & " = load.i64 " & Acc_Ptr & ", align 8");
         Emit_Inst (Ctx.E, NewV & " = add.i64 " & OldV & ", " & Delta_Reg);
         Emit_Inst (Ctx.E, "store.i64 " & NewV & ", " & Acc_Ptr & ", align 8");
      end Add_Acc;

      procedure Walk_Rec_CL (Rec_P : String; Rec_Pir : String; Rec_T : TREE; CL : TREE; Cur_Al : Natural) is
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
            return;
         end if;
         if not Is_Void_Tree (D (AS_DECL_S, CL)) then
            declare
               DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
               DN : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, DN);
                  if KIND (DN) = DN_VARIABLE_DECL then
                     declare
                        NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DN));
                        CID : TREE;
                     begin
                        while not IS_EMPTY (NS) loop
                           POP (NS, CID);
                           declare
                              CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                              CK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Canonical_Def (CID));
                           begin
                              if Ctx.Fields.Contains (CK) and then Type_Has_Dyn_Arr (Ctx, CT) then
                                 declare
                                    FE : constant Field_Entry := Ctx.Fields.Element (CK);
                                    FP : constant String := Emit_Field_Addr (Ctx, Rec_P, Rec_Pir, FE, "bfsfp");
                                    FA : constant Natural := Natural'Max (1, Natural'Min (Cur_Al, (if FE.Has_Explicit_Offset then 1 else 8)));
                                 begin
                                    Emit_Bio_Flat_Dyn_Size (Ctx, FP, CT, Acc_Ptr, Max_Align => FA);
                                 end;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end loop;
            end;
         end if;
         declare
            VP : constant TREE := D (AS_VARIANT_PART, CL);
         begin
            if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
              and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
            then
               declare
                  D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
                  DK    : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, D_Def);
               begin
                  if Ctx.Fields.Contains (DK) then
                     declare
                        DFE   : constant Field_Entry := Ctx.Fields.Element (DK);
                        DT_A  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
                        DTI_D : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                        D64   : constant String := Emit_Load_Field_I64 (Ctx, Rec_P, Rec_Pir, DFE, DT_A, DTI_D, Max_Align => Cur_Al);
                        procedure Handle_Var (C : in out Context; VCL : TREE) is
                        begin
                           Walk_Rec_CL (Rec_P, Rec_Pir, Rec_T, VCL, Cur_Al);
                        end Handle_Var;
                        procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                     begin
                        Dispatch_V (Ctx, VP, D64, DT_A, "bfsv");
                     end;
                  end if;
               end;
            end if;
         end;
      end Walk_Rec_CL;
   begin
      if CTI_Top.Kind = TK_Constrained_Array and then CTI_Top.Is_Dynamic then
         declare
            ETI   : constant Type_Info := Get_Type_Info (Ctx, CTI_Top.Elem_Type);
            Is_DE : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
            EAl   : constant Natural := Elem_Storage_Align (ETI);
            ESz   : constant Natural := Elem_Storage_Size (ETI);
            ND_A  : constant Natural := Natural'Max (1, Natural'Min (CTI_Top.NDims, Max_Array_Dims));
            DAl   : constant Natural := Natural'Max (1, Natural'Min (8, Max_Align));
            Desc  : Expr_Val;
            Tot64 : Unbounded_String;
            Byt   : Unbounded_String;
         begin
            Emit_Unpack_Arr_Desc (Ctx, Elem_Ptr, Elem_Type, Desc, Align => DAl);
            Emit_Array_Byte_Size_I64 (Ctx, Desc.First_Regs, Desc.Last_Regs, ND_A, ESz, Tot64, Byt, Is_Bit_Packed => CTI_Top.Is_Bit_Packed);
            Add_Acc (Img (Long_Long_Integer (ND_A * 16)));
            Add_Acc (To_String (Byt));
            if Is_DE or else Type_Has_Dyn_Arr (Ctx, CTI_Top.Elem_Type) then
               declare
                  Zero64 : constant String := Next_Reg (Ctx.E, "bfs0");
                  L_H    : constant String := Next_Label (Ctx.E, "bfsh");
                  L_B    : constant String := Next_Label (Ctx.E, "bfsb");
                  L_E    : constant String := Next_Label (Ctx.E, "bfse");
                  IR     : constant String := Next_Reg (Ctx.E, "bfsi");
                  Cmp_R  : constant String := Next_Reg (Ctx.E, "bfsc");
                  Off_R  : constant String := Next_Reg (Ctx.E, "bfsio");
                  EP_R   : constant String := Next_Reg (Ctx.E, "bfsp");
                  Nxt_R  : constant String := Next_Reg (Ctx.E, "bfsnx");
               begin
                  Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Zero64 & ")");
                  Emit_Label (Ctx.E, L_H, IR & ": i64");
                  Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & IR & ", " & To_String (Tot64));
                  Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_B & ", " & L_E);
                  Emit_Label (Ctx.E, L_B);
                  Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & IR & ", " & Img (ESz));
                  Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & To_String (Desc.Reg) & ", " & Off_R & " [inbounds]");
                  Emit_Bio_Flat_Dyn_Size (Ctx, EP_R, CTI_Top.Elem_Type, Acc_Ptr, Max_Align => (if Is_DE then 8 else EAl));
                  Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & IR & ", 1");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt_R & ")");
                  Emit_Label (Ctx.E, L_E);
               end;
            end if;
         end;
      elsif CTI_Top.Kind = TK_Record then
         declare
            BT : constant TREE := Subst_Base_Type (Ctx, Elem_Type);
         begin
            if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
               Walk_Rec_CL (Elem_Ptr, To_String (CTI_Top.Pir_Type), Elem_Type, D (SM_COMP_LIST, BT), Max_Align);
            end if;
         end;
      elsif CTI_Top.Kind = TK_Constrained_Array and then not CTI_Top.Is_Dynamic then
         declare
            ETI : constant Type_Info := Get_Type_Info (Ctx, CTI_Top.Elem_Type);
            ESz : constant Natural := Elem_Storage_Size (ETI);
            Total_Elems : Integer_64;
            Ovf         : Boolean;
         begin
            Static_Array_Total_Elems (CTI_Top, Total_Elems, Ovf);
            if not Ovf and then Total_Elems > 0 then
               declare
                  El_Al  : constant Natural :=
                    (if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then Max_Align
                     else Natural'Max (1, Natural'Min (Max_Align, Natural'Max (1, ETI.Align))));
                  Zero64 : constant String := Next_Reg (Ctx.E, "bfx0");
                  L_H    : constant String := Next_Label (Ctx.E, "bfxh");
                  L_B    : constant String := Next_Label (Ctx.E, "bfxb");
                  L_E    : constant String := Next_Label (Ctx.E, "bfxe");
                  IR     : constant String := Next_Reg (Ctx.E, "bfxi");
                  Cmp_R  : constant String := Next_Reg (Ctx.E, "bfxc");
                  Off_R  : constant String := Next_Reg (Ctx.E, "bfxo");
                  EP_R   : constant String := Next_Reg (Ctx.E, "bfxp");
                  Nxt_R  : constant String := Next_Reg (Ctx.E, "bfxn");
               begin
                  Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Zero64 & ")");
                  Emit_Label (Ctx.E, L_H, IR & ": i64");
                  Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & IR & ", " & Img (Long_Long_Integer (Total_Elems)));
                  Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_B & ", " & L_E);
                  Emit_Label (Ctx.E, L_B);
                  Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & IR & ", " & Img (ESz));
                  Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & Elem_Ptr & ", " & Off_R & " [inbounds]");
                  Emit_Bio_Flat_Dyn_Size (Ctx, EP_R, CTI_Top.Elem_Type, Acc_Ptr, Max_Align => El_Al);
                  Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & IR & ", 1");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt_R & ")");
                  Emit_Label (Ctx.E, L_E);
               end;
            end if;
         end;
      end if;
   end Emit_Bio_Flat_Dyn_Size;

   procedure Emit_Bio_Flat_Dyn_Transfer
     (Ctx       : in out Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Flat_Buf  : String;
      Off_Ptr   : String;
      Is_Pack   : Boolean;
      Max_Align : Natural := 8)
   is
      CTI_Top : constant Type_Info := Get_Type_Info (Ctx, Elem_Type);

      procedure Advance_Flat (Bytes_Reg : String; Cur_Ptr_Out : out Unbounded_String) is
         CurO : constant String := Next_Reg (Ctx.E, "bfo");
         PtrR : constant String := Next_Reg (Ctx.E, "bfp");
         NxtO : constant String := Next_Reg (Ctx.E, "bfn");
      begin
         Emit_Inst (Ctx.E, CurO & " = load.i64 " & Off_Ptr & ", align 8");
         Emit_Inst (Ctx.E, PtrR & " = ptr_add.i64 " & Flat_Buf & ", " & CurO & " [inbounds]");
         Emit_Inst (Ctx.E, NxtO & " = add.i64 " & CurO & ", " & Bytes_Reg);
         Emit_Inst (Ctx.E, "store.i64 " & NxtO & ", " & Off_Ptr & ", align 8");
         Cur_Ptr_Out := To_Unbounded_String (PtrR);
      end Advance_Flat;

      procedure Walk_Rec_CL (Rec_P : String; Rec_Pir : String; Rec_T : TREE; CL : TREE; Cur_Al : Natural) is
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
            return;
         end if;
         if not Is_Void_Tree (D (AS_DECL_S, CL)) then
            declare
               DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
               DN : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, DN);
                  if KIND (DN) = DN_VARIABLE_DECL then
                     declare
                        NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DN));
                        CID : TREE;
                     begin
                        while not IS_EMPTY (NS) loop
                           POP (NS, CID);
                           declare
                              CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                              CK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Canonical_Def (CID));
                           begin
                              if Ctx.Fields.Contains (CK) and then Type_Has_Dyn_Arr (Ctx, CT) then
                                 declare
                                    FE : constant Field_Entry := Ctx.Fields.Element (CK);
                                    FP : constant String := Emit_Field_Addr (Ctx, Rec_P, Rec_Pir, FE, "bftfp");
                                    FA : constant Natural := Natural'Max (1, Natural'Min (Cur_Al, (if FE.Has_Explicit_Offset then 1 else 8)));
                                 begin
                                    Emit_Bio_Flat_Dyn_Transfer (Ctx, FP, CT, Flat_Buf, Off_Ptr, Is_Pack, Max_Align => FA);
                                 end;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end loop;
            end;
         end if;
         declare
            VP : constant TREE := D (AS_VARIANT_PART, CL);
         begin
            if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
              and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
            then
               declare
                  D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
                  DK    : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, D_Def);
               begin
                  if Ctx.Fields.Contains (DK) then
                     declare
                        DFE   : constant Field_Entry := Ctx.Fields.Element (DK);
                        DT_A  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
                        DTI_D : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                        D64   : constant String := Emit_Load_Field_I64 (Ctx, Rec_P, Rec_Pir, DFE, DT_A, DTI_D, Max_Align => Cur_Al);
                        procedure Handle_Var (C : in out Context; VCL : TREE) is
                        begin
                           Walk_Rec_CL (Rec_P, Rec_Pir, Rec_T, VCL, Cur_Al);
                        end Handle_Var;
                        procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                     begin
                        Dispatch_V (Ctx, VP, D64, DT_A, "bftv");
                     end;
                  end if;
               end;
            end if;
         end;
      end Walk_Rec_CL;
   begin
      if CTI_Top.Kind = TK_Constrained_Array and then CTI_Top.Is_Dynamic then
         declare
            ETI     : constant Type_Info := Get_Type_Info (Ctx, CTI_Top.Elem_Type);
            Is_DE   : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
            EAl     : constant Natural := Elem_Storage_Align (ETI);
            ESz     : constant Natural := Elem_Storage_Size (ETI);
            ND_A    : constant Natural := Natural'Max (1, Natural'Min (CTI_Top.NDims, Max_Array_Dims));
            DAl     : constant Natural := Natural'Max (1, Natural'Min (8, Max_Align));
            Bnd_Ptr : constant String := Next_Reg (Ctx.E, "bftb");
            Bnd_Sz  : constant String := Img (Long_Long_Integer (ND_A * 16));
            FP_Bnd  : Unbounded_String;
            FP_Dat  : Unbounded_String;
            Desc_V  : Expr_Val;
            Tot64   : Unbounded_String;
            Byt     : Unbounded_String;
            DataP   : Unbounded_String;
         begin
            Emit_Inst (Ctx.E, Bnd_Ptr & " = ptr_add.i64 " & Elem_Ptr & ", 8 [inbounds]");
            Advance_Flat (Bnd_Sz, FP_Bnd);
            if Is_Pack then
               Emit_Inst (Ctx.E, "memcpy " & To_String (FP_Bnd) & ", " & Bnd_Ptr & ", " & Bnd_Sz & ", align 1");
               Emit_Unpack_Arr_Desc (Ctx, Elem_Ptr, Elem_Type, Desc_V, Align => DAl);
               Emit_Array_Byte_Size_I64 (Ctx, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Tot64, Byt, Is_Bit_Packed => CTI_Top.Is_Bit_Packed);
               Advance_Flat (To_String (Byt), FP_Dat);
               Emit_Inst (Ctx.E, "memcpy " & To_String (FP_Dat) & ", " & To_String (Desc_V.Reg) & ", " & To_String (Byt) & ", align 1");
               DataP := Desc_V.Reg;
            else
               Emit_Inst (Ctx.E, "memcpy " & Bnd_Ptr & ", " & To_String (FP_Bnd) & ", " & Bnd_Sz & ", align 1");
               Emit_Unpack_Arr_Desc (Ctx, Elem_Ptr, Elem_Type, Desc_V, Align => DAl);
               Emit_Array_Byte_Size_I64 (Ctx, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Tot64, Byt, Is_Bit_Packed => CTI_Top.Is_Bit_Packed);
               Advance_Flat (To_String (Byt), FP_Dat);
               Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "bft"), "ptr", DataP);
               Emit_Inst (Ctx.E, "memcpy " & To_String (DataP) & ", " & To_String (FP_Dat) & ", " & To_String (Byt) & ", align 1");
               declare
                  P0 : constant String := Next_Reg (Ctx.E, "bftp0");
               begin
                  Emit_Inst (Ctx.E, P0 & " = field_ptr @__ada_arr_desc, " & Elem_Ptr & ", 0");
                  Emit_Inst (Ctx.E, "store.ptr " & To_String (DataP) & ", " & P0 & ", align " & Img (DAl));
               end;
            end if;
            if Is_DE or else Type_Has_Dyn_Arr (Ctx, CTI_Top.Elem_Type) then
               declare
                  Zero64 : constant String := Next_Reg (Ctx.E, "bft0");
                  L_H    : constant String := Next_Label (Ctx.E, "bfth");
                  L_B    : constant String := Next_Label (Ctx.E, "bftb");
                  L_E    : constant String := Next_Label (Ctx.E, "bfte");
                  IR     : constant String := Next_Reg (Ctx.E, "bfti");
                  Cmp_R  : constant String := Next_Reg (Ctx.E, "bftc");
                  Off_R  : constant String := Next_Reg (Ctx.E, "bfto");
                  EP_R   : constant String := Next_Reg (Ctx.E, "bftp");
                  Nxt_R  : constant String := Next_Reg (Ctx.E, "bftn");
               begin
                  Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Zero64 & ")");
                  Emit_Label (Ctx.E, L_H, IR & ": i64");
                  Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & IR & ", " & To_String (Tot64));
                  Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_B & ", " & L_E);
                  Emit_Label (Ctx.E, L_B);
                  Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & IR & ", " & Img (ESz));
                  Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & To_String (DataP) & ", " & Off_R & " [inbounds]");
                  Emit_Bio_Flat_Dyn_Transfer (Ctx, EP_R, CTI_Top.Elem_Type, Flat_Buf, Off_Ptr, Is_Pack,
                    Max_Align => (if Is_DE then 8 else EAl));
                  Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & IR & ", 1");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt_R & ")");
                  Emit_Label (Ctx.E, L_E);
               end;
            end if;
         end;
      elsif CTI_Top.Kind = TK_Record then
         declare
            BT : constant TREE := Subst_Base_Type (Ctx, Elem_Type);
         begin
            if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
               Walk_Rec_CL (Elem_Ptr, To_String (CTI_Top.Pir_Type), Elem_Type, D (SM_COMP_LIST, BT), Max_Align);
            end if;
         end;
      elsif CTI_Top.Kind = TK_Constrained_Array and then not CTI_Top.Is_Dynamic then
         declare
            ETI : constant Type_Info := Get_Type_Info (Ctx, CTI_Top.Elem_Type);
            ESz : constant Natural := Elem_Storage_Size (ETI);
            Total_Elems : Integer_64;
            Ovf         : Boolean;
         begin
            Static_Array_Total_Elems (CTI_Top, Total_Elems, Ovf);
            if not Ovf and then Total_Elems > 0 then
               declare
                  El_Al  : constant Natural :=
                    (if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then Max_Align
                     else Natural'Max (1, Natural'Min (Max_Align, Natural'Max (1, ETI.Align))));
                  Zero64 : constant String := Next_Reg (Ctx.E, "bfy0");
                  L_H    : constant String := Next_Label (Ctx.E, "bfyh");
                  L_B    : constant String := Next_Label (Ctx.E, "bfyb");
                  L_E    : constant String := Next_Label (Ctx.E, "bfye");
                  IR     : constant String := Next_Reg (Ctx.E, "bfyi");
                  Cmp_R  : constant String := Next_Reg (Ctx.E, "bfyc");
                  Off_R  : constant String := Next_Reg (Ctx.E, "bfyo");
                  EP_R   : constant String := Next_Reg (Ctx.E, "bfyp");
                  Nxt_R  : constant String := Next_Reg (Ctx.E, "bfyn");
               begin
                  Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Zero64 & ")");
                  Emit_Label (Ctx.E, L_H, IR & ": i64");
                  Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & IR & ", " & Img (Long_Long_Integer (Total_Elems)));
                  Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_B & ", " & L_E);
                  Emit_Label (Ctx.E, L_B);
                  Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & IR & ", " & Img (ESz));
                  Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & Elem_Ptr & ", " & Off_R & " [inbounds]");
                  Emit_Bio_Flat_Dyn_Transfer (Ctx, EP_R, CTI_Top.Elem_Type, Flat_Buf, Off_Ptr, Is_Pack, Max_Align => El_Al);
                  Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & IR & ", 1");
                  Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt_R & ")");
                  Emit_Label (Ctx.E, L_E);
               end;
            end if;
         end;
      end if;
   end Emit_Bio_Flat_Dyn_Transfer;

   procedure Emit_Copy_Composite
     (Ctx         : in out Context;
      Dst_Ptr     : String;
      Src         : Expr_Val;
      Dst_Type    : TREE;
      Max_Align   : Natural := 8;
      Dst_Bit_Off : String := "")
   is
      DTI    : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
      Src_Al : constant Natural := (if Src.Align > 0 then Src.Align else Max_Align);
      Cl_Al  : constant Natural := Natural'Max (1, Natural'Min (Natural'Min (Natural'Max (1, DTI.Align), Max_Align), Src_Al));
   begin
      if DTI.Kind = TK_Constrained_Array and then not DTI.Is_Dynamic then
         -- Static null constrained array (Last < First) has padded Byte_Size > 0; never read/write past bounds!
         for D_I in 1 .. Natural'Min (DTI.NDims, Max_Array_Dims) loop
            if DTI.Dims (D_I).Is_Static and then DTI.Dims (D_I).Last < DTI.Dims (D_I).First then
               return;
            end if;
         end loop;
      end if;
      if DTI.Is_Bit_Packed or else (Src.Is_Bit_Packed and then Length (Src.Bit_Idx_Reg) > 0) or else Dst_Bit_Off'Length > 0 then
         declare
            ND     : constant Natural := Natural'Max (1, Natural'Min ((if DTI.NDims > 0 then DTI.NDims else 1), Max_Array_Dims));
            SF, SL : Str_Array_4;
            Tot64  : Unbounded_String;
            Byt    : Unbounded_String;
         begin
            if DTI.Kind = TK_Constrained_Array and then not DTI.Is_Dynamic then
               declare
                  N_Tot : Integer_64 := 1;
                  CR    : constant String := Next_Reg (Ctx.E, "pbcnt");
               begin
                  for D_I in 1 .. ND loop
                     if DTI.Dims (D_I).Last >= DTI.Dims (D_I).First then
                        N_Tot := N_Tot * (DTI.Dims (D_I).Last - DTI.Dims (D_I).First + 1);
                     else
                        N_Tot := 0;
                     end if;
                  end loop;
                  Emit_Inst (Ctx.E, CR & " = const.i64 " & Img (Long_Long_Integer (N_Tot)));
                  Tot64 := To_Unbounded_String (CR);
               end;
            else
               for D_Idx in 1 .. ND loop
                  Get_Array_Dim_Bounds (Ctx, Src, D_Idx, SF (D_Idx), SL (D_Idx));
               end loop;
               Emit_Array_Byte_Size_I64 (Ctx, SF, SL, ND, 1, Tot64, Byt, Is_Bit_Packed => True);
            end if;
            Emit_Packed_Bit_Copy
              (Ctx, Dst_Ptr, Dst_Bit_Off, To_String (Src.Reg), To_String (Src.Bit_Idx_Reg),
               To_String (Tot64), May_Alias => True);
            return;
         end;
      end if;
      if DTI.Kind = TK_Record or else (DTI.Kind = TK_Constrained_Array and then not DTI.Is_Dynamic) then
         if DTI.Byte_Size > 0 then
            Emit_Inst (Ctx.E,
              "memmove " & Dst_Ptr & ", " & To_String (Src.Reg) & ", " &
              Img (DTI.Byte_Size) & ", align " & Img (Cl_Al));
         end if;
         -- Recursively deep-copy any embedded dynamic constrained array fields (@__ada_arr_desc)
         if Type_Has_Dyn_Arr (Ctx, Dst_Type) then
            Emit_Deep_Copy_Elem_At (Ctx, Dst_Ptr, Dst_Type, Max_Align => Cl_Al);
         end if;
      elsif DTI.Kind = TK_Unconstrained_Array or else DTI.Is_Dynamic then
         -- Copy based on Src's dynamic length across all dimensions (with super-null-safe overflow check + deep copy!)
         declare
            ETI    : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
            Is_DE  : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
            EAl    : constant Natural := Elem_Storage_Align (ETI);
            Mem_Al : constant Natural := Natural'Max (1, Natural'Min (Natural'Min (EAl, Max_Align), Src_Al));
            ESz    : constant Natural := Elem_Storage_Size (ETI);
            ND     : constant Natural := Natural'Max (1, Natural'Min ((if DTI.NDims > 0 then DTI.NDims else 1), Max_Array_Dims));
            SF, SL : Str_Array_4;
            Tot64  : Unbounded_String;
            Byt    : Unbounded_String;
         begin
            for D_Idx in 1 .. ND loop
               Get_Array_Dim_Bounds (Ctx, Src, D_Idx, SF (D_Idx), SL (D_Idx));
            end loop;
            Emit_Array_Byte_Size_I64 (Ctx, SF, SL, ND, ESz, Tot64, Byt, Is_Bit_Packed => DTI.Is_Bit_Packed);
            Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & To_String (Src.Reg) & ", " & To_String (Byt) & ", align " & Img (Mem_Al));
            -- Deep-copy any embedded dynamic constrained array components in each copied element!
            if Is_DE or else Type_Has_Dyn_Arr (Ctx, DTI.Elem_Type) then
               declare
                  Zero64 : constant String := Next_Reg (Ctx.E, "duc0");
                  L_Hdr  : constant String := Next_Label (Ctx.E, "duch");
                  L_Body : constant String := Next_Label (Ctx.E, "ducb");
                  L_End  : constant String := Next_Label (Ctx.E, "duce");
                  Idx_R  : constant String := Next_Reg (Ctx.E, "duci");
                  Cmp_R  : constant String := Next_Reg (Ctx.E, "ducc");
                  Off_R  : constant String := Next_Reg (Ctx.E, "duco");
                  EP_R   : constant String := Next_Reg (Ctx.E, "ducep");
                  Nxt_R  : constant String := Next_Reg (Ctx.E, "ducn");
               begin
                  Emit_Inst (Ctx.E, Zero64 & " = const.i64 0");
                  Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Zero64 & ")");
                  Emit_Label (Ctx.E, L_Hdr, Idx_R & ": i64");
                  Emit_Inst (Ctx.E, Cmp_R & " = cmp_lt_s.i64 " & Idx_R & ", " & To_String (Tot64));
                  Emit_Term (Ctx.E, "br " & Cmp_R & ", " & L_Body & ", " & L_End);
                  Emit_Label (Ctx.E, L_Body);
                  Emit_Inst (Ctx.E, Off_R & " = mul.i64 " & Idx_R & ", " & Img (ESz));
                  Emit_Inst (Ctx.E, EP_R & " = ptr_add.i64 " & Dst_Ptr & ", " & Off_R & " [inbounds]");
                  Emit_Deep_Copy_Elem_At (Ctx, EP_R, DTI.Elem_Type, Max_Align => Natural'Min (8, Max_Align));
                  Emit_Inst (Ctx.E, Nxt_R & " = add.i64 " & Idx_R & ", 1");
                  Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Nxt_R & ")");
                  Emit_Label (Ctx.E, L_End);
               end;
            end if;
         end;
      end if;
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
      DTI : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
   begin
      if Is_Void_Tree (Init_Node) then
         return;
      end if;
      if KIND (Init_Node) = DN_QUALIFIED then
         declare
            Qual_T : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Init_Node));
            QTI    : constant Type_Info := (if not Is_Void_Tree (Qual_T) then Get_Type_Info (Ctx, Qual_T) else DTI);
         begin
            if not Is_Void_Tree (Qual_T)
              and then QTI.Kind in TK_Constrained_Array | TK_Unconstrained_Array
              and then DTI.Kind in TK_Constrained_Array | TK_Unconstrained_Array
            then
               -- P3-3.6 / P5-R4: Evaluate qualified array with Qual_T first (enforcing Qual_T's exact bounds),
               -- then check/slide into Dst_Type!
               declare
                  Src  : constant Expr_Val := Emit_Expr (Ctx, Init_Node, Qual_T);
                  ND_A : constant Natural := Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims));
                  Tgt  : Expr_Val;
               begin
                  if Ctx.Enable_Checks then
                     Tgt.Kind := EK_Slice; Tgt.Ada_Type := Dst_Type; Tgt.NDims := ND_A;
                     for D_I in 1 .. ND_A loop
                        if Length (Dst_Firsts (D_I)) > 0 then
                           Tgt.First_Regs (D_I) := Dst_Firsts (D_I);
                           Tgt.Last_Regs (D_I)  := Dst_Lasts (D_I);
                        elsif D_I <= DTI.NDims and then not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) then
                           Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
                        end if;
                     end loop;
                     if Exact_Bounds then
                        declare
                           AV : constant Array_View := Resolve_Array_View (Ctx, Src);
                        begin
                           Emit_Exact_Bounds_Check (Ctx, AV.Firsts, AV.Lasts, Tgt.First_Regs, Tgt.Last_Regs, ND_A);
                        end;
                     else
                        Emit_Array_Length_Check (Ctx, Tgt, Src, ND_A);
                     end if;
                  end if;
                  Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align => Max_Align);
               end;
            else
               Emit_Init_Composite (Ctx, Dst_Ptr, Dst_Type, D (AS_EXP, Init_Node), Dst_Firsts, Dst_Lasts, Exact_Bounds => True, Max_Align => Max_Align);
               if not Is_Void_Tree (Qual_T) and then QTI.Kind = TK_Record then
                  Emit_Discriminant_Check (Ctx, Dst_Ptr, Qual_T, Is_Access => False);
               end if;
            end if;
         end;
         return;
      end if;
      if KIND (Init_Node) = DN_PARENTHESIZED then
         if DTI.Kind = TK_Constrained_Array
           and then not Is_Void_Tree (D (AS_EXP, Init_Node))
           and then KIND (D (AS_EXP, Init_Node)) in DN_AGGREGATE | DN_STRING_LITERAL
         then
            -- LRM 4.3.2(5)+(9) (c43205f): parenthesized aggregate loses applicable index constraint
            -- (lower bound comes from base index subtype 'FIRST), and as an aggregate component must match Dst_Type bounds!
            declare
               Base_Arr : constant TREE := Subst_Base_Type (Ctx, Dst_Type);
               Src      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Init_Node), Base_Arr);
               ND_A     : constant Natural := Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims));
            begin
               if Ctx.Enable_Checks then
                  if Exact_Bounds then
                     declare
                        SV_W : constant Array_View := Resolve_Array_View (Ctx, Src);
                        DF, DL : Str_Array_4;
                     begin
                        for D_I in 1 .. ND_A loop
                           if Length (Dst_Firsts (D_I)) > 0 then
                              DF (D_I) := Dst_Firsts (D_I);
                              DL (D_I) := Dst_Lasts (D_I);
                           else
                              Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, DF (D_I), DL (D_I));
                           end if;
                        end loop;
                        Emit_Exact_Bounds_Check (Ctx, SV_W.Firsts, SV_W.Lasts, DF, DL, ND_A);
                     end;
                  else
                     declare
                        Tgt : Expr_Val;
                     begin
                        Tgt.Kind := EK_Slice; Tgt.Ada_Type := Dst_Type; Tgt.NDims := ND_A;
                        for D_I in 1 .. ND_A loop
                           if Length (Dst_Firsts (D_I)) > 0 then
                              Tgt.First_Regs (D_I) := Dst_Firsts (D_I);
                              Tgt.Last_Regs (D_I)  := Dst_Lasts (D_I);
                           else
                              Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
                           end if;
                        end loop;
                        Emit_Array_Length_Check (Ctx, Tgt, Src, ND_A);
                     end;
                  end if;
               end if;
               Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align => Max_Align);
            end;
            return;
         end if;
         Emit_Init_Composite (Ctx, Dst_Ptr, Dst_Type, D (AS_EXP, Init_Node), Dst_Firsts, Dst_Lasts, Exact_Bounds => Exact_Bounds, Max_Align => Max_Align);
         return;
      end if;

      if KIND (Init_Node) = DN_AGGREGATE then
         if DTI.Kind = TK_Record then
            declare
               package Tree_Vecs is new Ada.Containers.Vectors (Natural, TREE);
               Norm     : TREE := D (SM_NORMALIZED_COMP_S, Init_Node);
               Comps    : SEQ_TYPE;
               C_Exp    : TREE;
               Base_Rec : constant TREE := Subst_Base_Type (Ctx, Dst_Type);
               -- Collect component IDs in field order (discriminants + fixed + active variant; unbounded P6-W5.12!)
               Comp_Ids    : Tree_Vecs.Vector;
               Disc_Vals   : array (0 .. 31) of Integer_64 := (others => 0);
               Disc_Static : array (0 .. 31) of Boolean := (others => False);
               Disc_Ids    : array (0 .. 31) of TREE := (others => CONST_VOID);
               N_Discs     : Natural := 0;
               Bound_Discs : Temp_Var_Scope;

               procedure Gather_Ids (DS : TREE; Is_Disc : Boolean := False) is
                  DL  : SEQ_TYPE;
                  D_N : TREE;
               begin
                  if Is_Void_Tree (DS) then return; end if;
                  DL := LIST (DS);
                  while not IS_EMPTY (DL) loop
                     POP (DL, D_N);
                     if KIND (D_N) = DN_VARIABLE_DECL or else KIND (D_N) = DN_DSCRMT_DECL then
                        declare
                           NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, D_N));
                           ID : TREE;
                        begin
                           while not IS_EMPTY (NS) loop
                              POP (NS, ID);
                              Comp_Ids.Append (ID);
                              if Is_Disc and then N_Discs < 32 then
                                 Disc_Ids (N_Discs) := ID;
                                 N_Discs := N_Discs + 1;
                              end if;
                           end loop;
                        end;
                     end if;
                  end loop;
               end Gather_Ids;

               function Match_Variant_Choice (Ch : TREE; Val : Integer_64) return Boolean is
               begin
                  if KIND (Ch) = DN_CHOICE_OTHERS then
                     return True;
                  elsif KIND (Ch) = DN_CHOICE_EXP then
                     declare
                        SV : constant TREE := Safe_SM_Value (D (AS_EXP, Ch));
                     begin
                        return Has_Static_Val (SV) and then Eval_Int64 (SV) = Val;
                     end;
                  elsif KIND (Ch) = DN_CHOICE_RANGE then
                     declare
                        Lo, Hi : Integer_64;
                     begin
                        return Try_Get_Static_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), Lo, Hi)
                          and then Val >= Lo and then Val <= Hi;
                     end;
                  end if;
                  return False;
               end Match_Variant_Choice;

               procedure Gather_Comp_List (CL : TREE) is
               begin
                  if Is_Void_Tree (CL) then return; end if;
                  Gather_Ids (D (AS_DECL_S, CL));
                  declare
                     VP : constant TREE := D (AS_VARIANT_PART, CL);
                  begin
                     if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART then
                        declare
                           DN_Name : constant TREE := D (AS_NAME, VP);
                           D_Def   : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (DN_Name)));
                           D_Val   : Integer_64 := 0;
                           Has_Val : Boolean := False;
                           VS      : constant TREE := D (AS_VARIANT_S, VP);
                           VL      : SEQ_TYPE := (if not Is_Void_Tree (VS) then LIST (VS) else MAKE);
                           VN      : TREE;
                           Matched : TREE := CONST_VOID;
                           Others_V : TREE := CONST_VOID;
                        begin
                           for I in 0 .. N_Discs - 1 loop
                              if (Canonical_Def (Disc_Ids (I)) = D_Def
                                  or else Sym_Name (Canonical_Def (Disc_Ids (I))) = Sym_Name (D_Def))
                                and then Disc_Static (I)
                              then
                                 D_Val := Disc_Vals (I);
                                 Has_Val := True;
                                 exit;
                              end if;
                           end loop;
                           while not IS_EMPTY (VL) loop
                              POP (VL, VN);
                              if KIND (VN) = DN_VARIANT then
                                 declare
                                    CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, VN));
                                    Ch : TREE;
                                 begin
                                    while not IS_EMPTY (CS) loop
                                       POP (CS, Ch);
                                       if KIND (Ch) = DN_CHOICE_OTHERS then
                                          Others_V := VN;
                                       elsif Has_Val and then Match_Variant_Choice (Ch, D_Val) then
                                          Matched := VN;
                                          exit;
                                       end if;
                                    end loop;
                                 end;
                                 exit when not Is_Void_Tree (Matched);
                              end if;
                           end loop;
                           if Is_Void_Tree (Matched) then
                              Matched := Others_V;
                           end if;
                           if not Is_Void_Tree (Matched) then
                              Gather_Comp_List (D (AS_COMP_LIST, Matched));
                           end if;
                        end;
                     end if;
                  end;
               end Gather_Comp_List;

               function Emit_Field_Ptr_For (CID : TREE; Fallback_Idx : Natural) return String is
                  CK : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
                  FP : constant String := Next_Reg (Ctx.E, "afp");
               begin
                  if Ctx.Fields.Contains (CK) then
                     declare
                        FE : constant Field_Entry := Ctx.Fields.Element (CK);
                     begin
                        if not FE.In_Union and then not FE.Has_Explicit_Offset then
                           Emit_Inst (Ctx.E,
                             FP & " = field_ptr " & To_String (DTI.Pir_Type) & ", " & Dst_Ptr & ", " & Img (FE.Field_Idx));
                        else
                           declare
                              Off_R : constant String := Next_Reg (Ctx.E, "afo");
                           begin
                              Emit_Inst (Ctx.E, Off_R & " = const.i64 " & Img (FE.Byte_Offset));
                              Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Dst_Ptr & ", " & Off_R & " [inbounds]");
                           end;
                        end if;
                     end;
                  else
                     Emit_Inst (Ctx.E,
                       FP & " = field_ptr " & To_String (DTI.Pir_Type) & ", " & Dst_Ptr & ", " & Img (Fallback_Idx));
                  end if;
                  return FP;
               end Emit_Field_Ptr_For;
            begin
               if KIND (Base_Rec) /= DN_RECORD then
                  return;
               end if;
               if Is_Void_Tree (Norm) then
                  Norm := D (AS_GENERAL_ASSOC_S, Init_Node);
               end if;
               Gather_Ids (D (SM_DISCRIMINANT_S, Base_Rec), Is_Disc => True);
               -- Peek static discriminant values from Norm so Gather_Comp_List selects the active variant!
               declare
                  Peek : SEQ_TYPE := LIST (Norm);
                  PE   : TREE;
                  DI_I : Natural := 0;
               begin
                  while not IS_EMPTY (Peek) and then DI_I < N_Discs loop
                     POP (Peek, PE);
                     if KIND (PE) = DN_ASSOC or else KIND (PE) = DN_NAMED then
                        PE := D (AS_EXP, PE);
                     end if;
                     if not Is_Void_Tree (PE) and then Has_Static_Val (Safe_SM_Value (PE)) then
                        Disc_Vals (DI_I) := Eval_Int64 (Safe_SM_Value (PE));
                        Disc_Static (DI_I) := True;
                     end if;
                     DI_I := DI_I + 1;
                  end loop;
               end;
               if not Is_Void_Tree (D (SM_COMP_LIST, Base_Rec)) then
                  Gather_Comp_List (D (SM_COMP_LIST, Base_Rec));
               end if;
               -- Zero-init record buffer first so padding/inactive union bytes are deterministic
               if DTI.Byte_Size > 0 then
                  Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI.Byte_Size) & ", align " & Img (Natural'Max (1, Natural'Min (Natural'Max (1, DTI.Align), Max_Align))));
               end if;
               Comps := LIST (Norm);
               declare
                  Idx : Natural := 0;
               begin
                  while not IS_EMPTY (Comps) and then Idx < Natural (Comp_Ids.Length) loop
                     POP (Comps, C_Exp);
                     if KIND (C_Exp) = DN_ASSOC or else KIND (C_Exp) = DN_NAMED then
                        C_Exp := D (AS_EXP, C_Exp);
                     end if;
                     declare
                        CID   : constant TREE := Comp_Ids.Element (Idx);
                        CID_K : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
                        CT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                        CTI   : constant Type_Info := Get_Type_Info (Ctx, CT);
                        FP    : constant String := Emit_Field_Ptr_For (CID, Idx);
                        Ov    : Comp_Saved_Overlay;
                     begin
                        Push_Comp_Saved_Overlay (Ctx, CID_K, CT, CTI, Ov);
                        -- LRM 3.7.2(5) / 3.8(4) (03_7-04): Check discriminant-dependent constrained access
                        -- component subtype even for null value, without re-evaluating non-discriminant exprs (c37003a).
                        declare
                           CT_R : constant TREE := Subst_Resolve_Type (Ctx, CT);
                           DT_C : constant TREE :=
                             (if not Is_Void_Tree (CT_R) and then KIND (CT_R) = DN_CONSTRAINED_ACCESS
                              then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, CT_R)) else CONST_VOID);
                           Rec_BT_A : constant TREE := Subst_Base_Type (Ctx, Dst_Type);
                        begin
                           if not Is_Void_Tree (DT_C)
                             and then not Ctx.Saved_Type_Discs.Contains (Tree_Key (DT_C))
                             and then not Ctx.Saved_Type_Ranges.Contains (Tree_Key (DT_C))
                             and then not Is_Void_Tree (Rec_BT_A) and then KIND (Rec_BT_A) = DN_RECORD
                             and then not Is_Void_Tree (D (SM_DISCRIMINANT_S, Rec_BT_A))
                             and then not IS_EMPTY (LIST (D (SM_DISCRIMINANT_S, Rec_BT_A)))
                           then
                              Emit_Type_Elab_Checks (Ctx, CT, Save_Allowed => False);
                           end if;
                        end;
                        if CTI.Kind = TK_Scalar then
                           declare
                              V    : constant Expr_Val := Emit_Expr (Ctx, C_Exp, CT);
                              DP   : constant String := To_String (CTI.Pir_Type);
                              VR   : constant String :=
                                Emit_Typed_Scalar_Convert
                                  (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                                   CT, DP, Check_Range => True);
                              CK_F : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
                           begin
                              Emit_Discriminant_Check (Ctx, VR, CT, Is_Access => True);
                              if Ctx.Fields.Contains (CK_F) and then Uses_Bitfield_Access (Ctx, Ctx.Fields.Element (CK_F), CT) then
                                 Emit_Bitfield_Store (Ctx, Dst_Ptr, Ctx.Fields.Element (CK_F), VR, DP, CT);
                              else
                                 declare
                                    St_Al : constant Natural :=
                                      Natural'Max (1, Natural'Min (Max_Align,
                                        (if Ctx.Fields.Contains (CK_F)
                                         then Explicit_Field_Align (Ctx.Fields.Element (CK_F), CTI.Align)
                                         else Natural'Max (1, CTI.Align))));
                                    MVR : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, DP, CT);
                                 begin
                                    Emit_Inst (Ctx.E,
                                      "store." & DP & " " & MVR &
                                      ", " & FP & ", align " & Img (St_Al));
                                 end;
                              end if;
                           end;
                           -- If this is a discriminant, bind it in Ctx.Vars for subsequent dynamic-array components!
                           if Idx < N_Discs then
                              declare
                                 DK : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
                                 DV : Var_Info;
                              begin
                                 DV.Kind       := VK_Local_Alloca;
                                 DV.Pir_Type   := CTI.Pir_Type;
                                 DV.Ada_Type   := CT;
                                 DV.Owner_Subp := Ctx.Cur_Subp_Key;
                                 if Ctx.Fields.Contains (DK) and then Uses_Bitfield_Access (Ctx, Ctx.Fields.Element (DK), CT) then
                                    DV.Pir_Name    := To_Unbounded_String (Dst_Ptr);
                                    DV.Is_Bitfield := True;
                                    DV.BF_FE       := Ctx.Fields.Element (DK);
                                    DV.Align       := 1;
                                 else
                                    DV.Pir_Name := To_Unbounded_String (FP);
                                    DV.Align    :=
                                      (if Ctx.Fields.Contains (DK)
                                       then Explicit_Field_Align (Ctx.Fields.Element (DK), CTI.Align)
                                       else CTI.Align);
                                 end if;
                                 Bind_Temp_Var (Ctx, Bound_Discs, DK, DV);
                              end;
                           end if;
                        else
                           declare
                              Has_Exp_Off : constant Boolean :=
                                Ctx.Fields.Contains (CID_K) and then Ctx.Fields.Element (CID_K).Has_Explicit_Offset;
                              Comp_Al     : constant Natural :=
                                Natural'Max (1, Natural'Min (Max_Align, (if Has_Exp_Off then 1 else Natural'Max (1, CTI.Align))));
                              Desc_Al     : constant Natural :=
                                Natural'Max (1, Natural'Min (Max_Align, (if Has_Exp_Off then 1 else 8)));
                           begin
                              Emit_Init_Nested_Comp (Ctx, FP, CT, CTI, C_Exp, Comp_Al => Comp_Al, Desc_Al => Desc_Al);
                           end;
                        end if;
                        Pop_Comp_Saved_Overlay (Ctx, Ov);
                     end;
                     Idx := Idx + 1;
                  end loop;
               end;
               Restore_Temp_Vars (Ctx, Bound_Discs);
            end;
            return;

         elsif DTI.Kind = TK_Constrained_Array or else DTI.Kind = TK_Unconstrained_Array then
            -- P6-W5.1: Sliding named (or mixed named/positional/string) multi-D aggregate without `others`!
            -- Evaluate with base array type via Pass-1 so named choices slide cleanly onto Dst_Type bounds.
            if DTI.Kind = TK_Constrained_Array and then not Exact_Bounds
              and then Is_Named_No_Others_Agg (Init_Node, Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims)))
            then
               declare
                  ND_A : constant Natural := Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims));
                  SV   : constant Expr_Val := Emit_Expr (Ctx, Init_Node, Dst_Type);
                  Tgt  : Expr_Val;
               begin
                  if Ctx.Enable_Checks then
                     Tgt.Kind := EK_Slice; Tgt.Ada_Type := Dst_Type; Tgt.NDims := ND_A;
                     for D_I in 1 .. ND_A loop
                        if Length (Dst_Firsts (D_I)) > 0 then
                           Tgt.First_Regs (D_I) := Dst_Firsts (D_I);
                           Tgt.Last_Regs (D_I)  := Dst_Lasts (D_I);
                        elsif D_I <= DTI.NDims and then not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) then
                           Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
                        end if;
                     end loop;
                     Emit_Array_Length_Check (Ctx, Tgt, SV, ND_A);
                  end if;
                  Emit_Copy_Composite (Ctx, Dst_Ptr, SV, Dst_Type, Max_Align => Max_Align);
                  return;
               end;
            end if;
            declare
               ETI    : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
               ND_Tot : constant Natural := Natural'Max (1, DTI.NDims);

               procedure Get_Dim_Lo_Hi
                 (Dim : Natural;
                  Lo  : out Unbounded_String;
                  Hi  : out Unbounded_String)
               is
               begin
                  if Dim <= Max_Array_Dims and then Length (Dst_Firsts (Dim)) > 0 then
                     Lo := Dst_Firsts (Dim);
                     Hi := Dst_Lasts (Dim);
                  elsif DTI.Kind = TK_Constrained_Array and then Dim <= DTI.NDims and then DTI.Dims (Dim).Is_Static then
                     Lo := To_Unbounded_String (Emit_Int_Const (Ctx, DTI.Dims (Dim).First, "i64", "af"));
                     Hi := To_Unbounded_String (Emit_Int_Const (Ctx, DTI.Dims (Dim).Last, "i64", "al"));
                  else
                     declare
                        RF : constant String := Next_Reg (Ctx.E, "af");
                        RL : constant String := Next_Reg (Ctx.E, "al");
                     begin
                        Emit_Inst (Ctx.E, RF & " = const.i64 1");
                        Emit_Inst (Ctx.E, RL & " = const.i64 0");
                        Lo := To_Unbounded_String (RF);
                        Hi := To_Unbounded_String (RL);
                     end;
                  end if;
               end Get_Dim_Lo_Hi;

               function Compute_Sub_Stride (Dim : Natural) return String is
                  Acc : Unbounded_String;
                  One : constant String := Next_Reg (Ctx.E, "st1");
               begin
                  Emit_Inst (Ctx.E, One & " = const.i64 1");
                  Acc := To_Unbounded_String (One);
                  for D_I in Dim + 1 .. ND_Tot loop
                     declare
                        FL, FH : Unbounded_String;
                        C6 : Unbounded_String;
                        Nx : constant String := Next_Reg (Ctx.E, "sm");
                     begin
                        Get_Dim_Lo_Hi (D_I, FL, FH);
                        C6 := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (FL), To_String (FH)));
                        Emit_Inst (Ctx.E, Nx & " = mul.i64 " & To_String (Acc) & ", " & To_String (C6));
                        Acc := To_Unbounded_String (Nx);
                     end;
                  end loop;
                  return To_String (Acc);
               end Compute_Sub_Stride;

               procedure Emit_Init_Array_Dim
                 (Cur_Ptr    : String;
                  Agg_Node   : TREE;
                  Dim        : Natural;
                  Check_Only : Boolean := False;
                  Base_Bit   : String := "0")
               is
                  Assocs : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Agg_Node));
                  Item   : TREE;
                  Pos    : Integer_64 := 0;
                  Lo_Reg : Unbounded_String;
                  Hi_Reg : Unbounded_String;
                  Stride : constant String := (if Dim < ND_Tot then Compute_Sub_Stride (Dim) else "");

                  -- P6-W5.2: Check inner subaggregate bounds even when outer dim has 0 iterations (LRM 4.3.2(8))
                  procedure Check_Subagg_Bounds (Sub_V : TREE) is
                     Unw_S : TREE := Sub_V;
                  begin
                     if not Ctx.Enable_Checks or else Dim >= ND_Tot then
                        return;
                     end if;
                     while not Is_Void_Tree (Unw_S) and then KIND (Unw_S) = DN_PARENTHESIZED loop
                        Unw_S := D (AS_EXP, Unw_S);
                     end loop;
                     if Is_Void_Tree (Unw_S) then
                        return;
                     elsif KIND (Unw_S) = DN_AGGREGATE then
                        Emit_Init_Array_Dim (Cur_Ptr, Unw_S, Dim + 1, Check_Only => True);
                     elsif KIND (Unw_S) = DN_STRING_LITERAL then
                        declare
                           SLen_I : constant Integer_64 := Integer_64 (Decode_Ada_String_Lit (Sym_Name (Unw_S))'Length);
                           D2Lo, D2Hi : Unbounded_String;
                           D2Len  : Unbounded_String;
                           Mis    : constant String := Next_Reg (Ctx.E, "nsmis");
                        begin
                           Get_Dim_Lo_Hi (Dim + 1, D2Lo, D2Hi);
                           D2Len := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (D2Lo), To_String (D2Hi)));
                           Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & Img (Long_Long_Integer (SLen_I)) & ", " & To_String (D2Len));
                           Emit_Check_Fail_If (Ctx, Mis);
                           if DTI.Kind = TK_Unconstrained_Array and then Dim + 1 <= DTI.NDims
                             and then not Is_Void_Tree (DTI.Dims (Dim + 1).Idx_Type)
                           then
                              declare
                                 BF, BL : Unbounded_String;
                                 BMis   : constant String := Next_Reg (Ctx.E, "nslo");
                              begin
                                 Emit_Index_Bounds (Ctx, DTI.Dims (Dim + 1).Idx_Type, BF, BL);
                                 Emit_Inst (Ctx.E, BMis & " = cmp_ne.i64 " & To_String (D2Lo) & ", " & To_String (BF));
                                 Emit_Check_Fail_If (Ctx, BMis);
                              end;
                           end if;
                        end;
                     end if;
                  end Check_Subagg_Bounds;

                  procedure Store_Elem_At (Off64 : String; Val_Node : TREE) is
                  begin
                     if Check_Only then
                        if Dim < ND_Tot then
                           Check_Subagg_Bounds (Val_Node);
                        end if;
                        return;
                     end if;
                     if Dim < ND_Tot then
                        declare
                           Scaled : constant String := Next_Reg (Ctx.E, "asc");
                           EP_S   : Unbounded_String;
                           Unw_V  : TREE := Val_Node;
                        begin
                           while not Is_Void_Tree (Unw_V) and then KIND (Unw_V) = DN_PARENTHESIZED loop
                              Unw_V := D (AS_EXP, Unw_V);
                           end loop;
                           Emit_Inst (Ctx.E, Scaled & " = mul.i64 " & Off64 & ", " & Stride);
                           if DTI.Is_Bit_Packed then
                              declare
                                 Next_B : Unbounded_String := To_Unbounded_String (Scaled);
                              begin
                                 if Base_Bit /= "0" then
                                    declare
                                       NB2 : constant String := Next_Reg (Ctx.E, "anb");
                                    begin
                                       Emit_Inst (Ctx.E, NB2 & " = add.i64 " & Base_Bit & ", " & Scaled);
                                       Next_B := To_Unbounded_String (NB2);
                                    end;
                                 end if;
                                 if not Is_Void_Tree (Unw_V) and then KIND (Unw_V) = DN_AGGREGATE then
                                    Emit_Init_Array_Dim (Cur_Ptr, Unw_V, Dim + 1, Base_Bit => To_String (Next_B));
                                 end if;
                              end;
                              return;
                           end if;
                           EP_S := To_Unbounded_String (Emit_Elem_Ptr (Ctx, ETI, Cur_Ptr, Scaled));
                           if not Is_Void_Tree (Unw_V) and then KIND (Unw_V) = DN_AGGREGATE then
                              Emit_Init_Array_Dim (To_String (EP_S), Unw_V, Dim + 1);
                           elsif not Is_Void_Tree (Unw_V) and then KIND (Unw_V) = DN_STRING_LITERAL then
                              declare
                                 SV  : constant Expr_Val := Emit_Expr (Ctx, Unw_V, Dst_Type);
                                 ESz : constant Natural := Elem_Storage_Size (ETI);
                                 Byt : constant String := Next_Reg (Ctx.E, "sby");
                              begin
                                 -- P3-3.8 / P5-R4: Check multi-D string sub-aggregate length & unconstrained lower bound!
                                 if Ctx.Enable_Checks then
                                    declare
                                       D2Lo, D2Hi, SF, SL : Unbounded_String;
                                       D2Len, SLen : Unbounded_String;
                                       Mis : constant String := Next_Reg (Ctx.E, "smis");
                                    begin
                                       Get_Dim_Lo_Hi (Dim + 1, D2Lo, D2Hi);
                                       Get_Array_Dim_Bounds (Ctx, SV, 1, SF, SL);
                                       D2Len := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (D2Lo), To_String (D2Hi)));
                                       SLen  := To_Unbounded_String (Emit_Dim_Len_I64 (Ctx, To_String (SF), To_String (SL)));
                                       Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & To_String (SLen) & ", " & To_String (D2Len));
                                       Emit_Check_Fail_If (Ctx, Mis);
                                       if DTI.Kind = TK_Unconstrained_Array and then Dim + 1 <= DTI.NDims
                                         and then not Is_Void_Tree (DTI.Dims (Dim + 1).Idx_Type)
                                       then
                                          declare
                                             BF, BL : Unbounded_String;
                                             BMis   : constant String := Next_Reg (Ctx.E, "slo");
                                          begin
                                             Emit_Index_Bounds (Ctx, DTI.Dims (Dim + 1).Idx_Type, BF, BL);
                                             Emit_Inst (Ctx.E, BMis & " = cmp_ne.i64 " & To_String (D2Lo) & ", " & To_String (BF));
                                             Emit_Check_Fail_If (Ctx, BMis);
                                          end;
                                       end if;
                                    end;
                                 end if;
                                 Emit_Inst (Ctx.E, Byt & " = mul.i64 " & Stride & ", " & Img (ESz));
                                 Emit_Inst (Ctx.E, "memcpy " & To_String (EP_S) & ", " & To_String (SV.Reg) & ", " & Byt & ", align " & Img (Natural'Max (1, Natural'Min (Natural'Max (1, ETI.Align), Max_Align))));
                              end;
                           end if;
                        end;
                     else
                        if DTI.Is_Bit_Packed then
                           declare
                              V  : constant Expr_Val := Emit_Expr (Ctx, Val_Node, DTI.Elem_Type);
                              VR : constant String :=
                                Emit_Typed_Scalar_Convert (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                                  DTI.Elem_Type, "i8", Check_Range => True);
                              Fin_Bit : Unbounded_String := To_Unbounded_String (Off64);
                           begin
                              if Base_Bit /= "0" then
                                 declare
                                    FB2 : constant String := Next_Reg (Ctx.E, "afb");
                                 begin
                                    Emit_Inst (Ctx.E, FB2 & " = add.i64 " & Base_Bit & ", " & Off64);
                                    Fin_Bit := To_Unbounded_String (FB2);
                                 end;
                              end if;
                              Emit_Bit_Store (Ctx, Cur_Ptr, To_String (Fin_Bit), VR);
                           end;
                           return;
                        end if;
                        declare
                           EP2 : constant String := Emit_Elem_Ptr (Ctx, ETI, Cur_Ptr, Off64);
                        begin
                           if ETI.Kind = TK_Scalar then
                              declare
                                 V  : constant Expr_Val := Emit_Expr (Ctx, Val_Node, DTI.Elem_Type);
                                 VR : constant String :=
                                   Emit_Typed_Scalar_Convert (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                                     DTI.Elem_Type, To_String (ETI.Pir_Type), Check_Range => True);
                              begin
                                 Emit_Discriminant_Check (Ctx, VR, DTI.Elem_Type, Is_Access => True);
                                 declare
                                    MVR : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, To_String (ETI.Pir_Type), DTI.Elem_Type);
                                 begin
                                    Emit_Inst (Ctx.E,
                                      "store." & To_String (ETI.Pir_Type) & " " & MVR &
                                      ", " & EP2 & ", align " & Img (Natural'Max (1, Natural'Min (Natural'Max (1, ETI.Align), Max_Align))));
                                 end;
                              end;
                           else
                              Emit_Init_Nested_Comp (Ctx, EP2, DTI.Elem_Type, ETI, Val_Node,
                                Comp_Al           => Natural'Max (1, Natural'Min (Max_Align, Natural'Max (1, ETI.Align))),
                                Desc_Al           => Natural'Min (8, Max_Align),
                                Check_Base_Bounds => False);
                           end if;
                        end;
                     end if;
                  end Store_Elem_At;
               begin
                  Get_Dim_Lo_Hi (Dim, Lo_Reg, Hi_Reg);

                  -- First pass: handle any "others => val" along this dimension
                  -- Skip indices covered by explicit positional/named choices so `val` is evaluated ONLY for uncovered slots (LRM 4.3.2 / c43210a)
                  declare
                     type Static_Span is record
                        Lo, Hi : Integer_64 := 0;
                     end record;
                     package Span_Vecs is new Ada.Containers.Vectors (Positive, Static_Span);
                     Spans      : Span_Vecs.Vector;
                     Pos_Cnt    : Integer_64 := 0;
                     Has_Dyn_Ch : Boolean := False;
                     Scan       : SEQ_TYPE := Assocs;
                     SIt        : TREE;
                     Others_Exp : TREE := CONST_VOID;
                  begin
                     while not IS_EMPTY (Scan) loop
                        POP (Scan, SIt);
                        if KIND (SIt) = DN_ASSOC or else KIND (SIt) = DN_NAMED then
                           declare
                              CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, SIt));
                              Ch : TREE;
                           begin
                              while not IS_EMPTY (CS) loop
                                 POP (CS, Ch);
                                 if KIND (Ch) = DN_CHOICE_OTHERS then
                                    Others_Exp := D (AS_EXP, SIt);
                                 elsif KIND (Ch) = DN_CHOICE_EXP then
                                    declare
                                       SV : constant TREE := Safe_SM_Value (D (AS_EXP, Ch));
                                    begin
                                       if Has_Static_Val (SV) then
                                          Spans.Append ((Lo => Eval_Int64 (SV), Hi => Eval_Int64 (SV)));
                                       else
                                          Has_Dyn_Ch := True;
                                       end if;
                                    end;
                                 elsif KIND (Ch) = DN_CHOICE_RANGE then
                                    declare
                                       SLo, SHi : Integer_64 := 0;
                                    begin
                                       if Try_Get_Static_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), SLo, SHi) then
                                          Spans.Append ((Lo => SLo, Hi => SHi));
                                       else
                                          Has_Dyn_Ch := True;
                                       end if;
                                    end;
                                 end if;
                              end loop;
                           end;
                        else
                           Pos_Cnt := Pos_Cnt + 1;
                        end if;
                     end loop;

                     -- P3-3.2: Always check Pos_Cnt <= DLen when OTHERS is present (prevents buffer overflow on excess positional elements / null arrays!)
                     if Ctx.Enable_Checks and then not Is_Void_Tree (Others_Exp) and then Pos_Cnt > 0 then
                        declare
                           DLen : constant String := Emit_Dim_Len_I64 (Ctx, To_String (Lo_Reg), To_String (Hi_Reg));
                           Ovf  : constant String := Next_Reg (Ctx.E, "apovf");
                        begin
                           Emit_Inst (Ctx.E, Ovf & " = cmp_gt_s.i64 " & Img (Long_Long_Integer (Pos_Cnt)) & ", " & DLen);
                           Emit_Check_Fail_If (Ctx, Ovf);
                        end;
                     end if;
                     if not Is_Void_Tree (Others_Exp) then
                        if Check_Only then
                           Check_Subagg_Bounds (Others_Exp);
                        else
                        declare
                           Tot64  : constant String := Emit_Dim_Len_I64 (Ctx, To_String (Lo_Reg), To_String (Hi_Reg));
                           L_Hdr  : constant String := Next_Label (Ctx.E, "agg_hdr");
                           L_Body : constant String := Next_Label (Ctx.E, "agg_bdy");
                           L_Step : constant String := Next_Label (Ctx.E, "agg_stp");
                           L_Done : constant String := Next_Label (Ctx.E, "agg_end");
                           I_Reg  : constant String := Next_Reg (Ctx.E, "ai");
                           Cond   : constant String := Next_Reg (Ctx.E, "ac");
                           Next_I : constant String := Next_Reg (Ctx.E, "ain");
                           Start64 : constant String :=
                             (if Pos_Cnt > 0 and then Spans.Is_Empty and then not Has_Dyn_Ch
                              then Img (Long_Long_Integer (Pos_Cnt)) else "0");
                        begin
                           -- P6-W5.2: If outer dim is empty (Tot64 = 0), still verify inner subaggregate bounds!
                           if Dim < ND_Tot and then Ctx.Enable_Checks then
                              declare
                                 Is_Z  : constant String := Next_Reg (Ctx.E, "aoz");
                                 L_Chk : constant String := Next_Label (Ctx.E, "aozc");
                                 L_Run : constant String := Next_Label (Ctx.E, "aozr");
                              begin
                                 Emit_Inst (Ctx.E, Is_Z & " = cmp_le_s.i64 " & Tot64 & ", 0");
                                 Emit_Term (Ctx.E, "br " & Is_Z & ", " & L_Chk & ", " & L_Run);
                                 Emit_Label (Ctx.E, L_Chk);
                                 Check_Subagg_Bounds (Others_Exp);
                                 Emit_Term (Ctx.E, "jmp " & L_Done);
                                 Emit_Label (Ctx.E, L_Run);
                              end;
                           end if;
                           Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Start64 & ")");
                           Emit_Label (Ctx.E, L_Hdr, I_Reg & ": i64");
                           Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & I_Reg & ", " & Tot64);
                           Emit_Term (Ctx.E, "br " & Cond & ", " & L_Body & ", " & L_Done);
                           Emit_Label (Ctx.E, L_Body);
                           if not Spans.Is_Empty and then not Has_Dyn_Ch then
                              -- Compute actual Ada index Idx64 = Lo_Reg + I_Reg and skip if covered by any static span
                              declare
                                 Idx64 : constant String := Next_Reg (Ctx.E, "oidx");
                                 Cov   : Unbounded_String;
                                 L_Do  : constant String := Next_Label (Ctx.E, "agg_do");
                              begin
                                 Emit_Inst (Ctx.E, Idx64 & " = add.i64 " & To_String (Lo_Reg) & ", " & I_Reg);
                                 for S_I in Spans.First_Index .. Spans.Last_Index loop
                                    declare
                                       C1  : constant String := Next_Reg (Ctx.E, "oc1");
                                       C2  : constant String := Next_Reg (Ctx.E, "oc2");
                                       InS : constant String := Next_Reg (Ctx.E, "oin");
                                       Sp  : constant Static_Span := Spans.Element (S_I);
                                    begin
                                       Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & Idx64 & ", " & Img (Long_Long_Integer (Sp.Lo)));
                                       Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & Idx64 & ", " & Img (Long_Long_Integer (Sp.Hi)));
                                       Emit_Inst (Ctx.E, InS & " = and.i8 " & C1 & ", " & C2);
                                       if S_I = Spans.First_Index then
                                          Cov := To_Unbounded_String (InS);
                                       else
                                          declare
                                             OrR : constant String := Next_Reg (Ctx.E, "oor");
                                          begin
                                             Emit_Inst (Ctx.E, OrR & " = or.i8 " & To_String (Cov) & ", " & InS);
                                             Cov := To_Unbounded_String (OrR);
                                          end;
                                       end if;
                                    end;
                                 end loop;
                                 Emit_Term (Ctx.E, "br " & To_String (Cov) & ", " & L_Step & ", " & L_Do);
                                 Emit_Label (Ctx.E, L_Do);
                              end;
                           end if;
                           Store_Elem_At (I_Reg, Others_Exp);
                           Emit_Term (Ctx.E, "jmp " & L_Step);
                           Emit_Label (Ctx.E, L_Step);
                           Emit_Inst (Ctx.E, Next_I & " = add.i64 " & I_Reg & ", 1 [unsafe_s]");
                           Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Next_I & ")");
                           Emit_Label (Ctx.E, L_Done);
                        end;
                        end if;
                     end if;
                     -- Check positional element count against dimension length when no OTHERS (c48009e, c48009f)
                     if Ctx.Enable_Checks and then Is_Void_Tree (Others_Exp)
                       and then Pos_Cnt > 0 and then Spans.Is_Empty and then not Has_Dyn_Ch
                     then
                        declare
                           DLen : constant String := Emit_Dim_Len_I64 (Ctx, To_String (Lo_Reg), To_String (Hi_Reg));
                           Mis  : constant String := Next_Reg (Ctx.E, "apmis");
                        begin
                           Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & DLen & ", " & Img (Long_Long_Integer (Pos_Cnt)));
                           Emit_Check_Fail_If (Ctx, Mis);
                        end;
                        -- LRM 4.3.2(9) (c43212a Case 1A): in unconstrained multi-D aggregate, a positional subaggregate
                        -- has lower bound Base_Idx'FIRST, which must match Lo_Reg from any named sibling subaggregate!
                        if DTI.Kind = TK_Unconstrained_Array and then Dim > 1
                          and then Dim <= DTI.NDims and then not Is_Void_Tree (DTI.Dims (Dim).Idx_Type)
                        then
                           declare
                              BF, BL : Unbounded_String;
                              BMis   : constant String := Next_Reg (Ctx.E, "aplo");
                           begin
                              Emit_Index_Bounds (Ctx, DTI.Dims (Dim).Idx_Type, BF, BL);
                              Emit_Inst (Ctx.E, BMis & " = cmp_ne.i64 " & To_String (Lo_Reg) & ", " & To_String (BF));
                              Emit_Check_Fail_If (Ctx, BMis);
                           end;
                        end if;
                     end if;
                  end;

                  -- Second pass: positional and named explicit elements
                  declare
                     Has_Named_R : Boolean := False;
                     Has_Others2 : Boolean := False;
                     Min_C64, Max_C64 : Unbounded_String;
                     Has_Valid_R : Unbounded_String;

                     procedure Update_Named_Range (Lo_V, Hi_V, Is_NE : String) is
                     begin
                        if not Has_Named_R then
                           Min_C64 := To_Unbounded_String (Lo_V);
                           Max_C64 := To_Unbounded_String (Hi_V);
                           Has_Valid_R := To_Unbounded_String (Is_NE);
                           Has_Named_R := True;
                        else
                           declare
                              NoV : constant String := Next_Reg (Ctx.E, "anv");
                              CL  : constant String := Next_Reg (Ctx.E, "acl");
                              WL  : constant String := Next_Reg (Ctx.E, "awl");
                              UL  : constant String := Next_Reg (Ctx.E, "aul");
                              ML  : constant String := Next_Reg (Ctx.E, "aml");
                              CH  : constant String := Next_Reg (Ctx.E, "ach");
                              WH  : constant String := Next_Reg (Ctx.E, "awh");
                              UH  : constant String := Next_Reg (Ctx.E, "auh");
                              MH  : constant String := Next_Reg (Ctx.E, "amh");
                              NV  : constant String := Next_Reg (Ctx.E, "ahv");
                           begin
                              Emit_Inst (Ctx.E, NoV & " = xor.i8 " & To_String (Has_Valid_R) & ", 1");
                              Emit_Inst (Ctx.E, CL & " = cmp_lt_s.i64 " & Lo_V & ", " & To_String (Min_C64));
                              Emit_Inst (Ctx.E, WL & " = or.i8 " & NoV & ", " & CL);
                              Emit_Inst (Ctx.E, UL & " = and.i8 " & Is_NE & ", " & WL);
                              Emit_Inst (Ctx.E, ML & " = select.i64 " & UL & ", " & Lo_V & ", " & To_String (Min_C64));
                              Emit_Inst (Ctx.E, CH & " = cmp_gt_s.i64 " & Hi_V & ", " & To_String (Max_C64));
                              Emit_Inst (Ctx.E, WH & " = or.i8 " & NoV & ", " & CH);
                              Emit_Inst (Ctx.E, UH & " = and.i8 " & Is_NE & ", " & WH);
                              Emit_Inst (Ctx.E, MH & " = select.i64 " & UH & ", " & Hi_V & ", " & To_String (Max_C64));
                              Emit_Inst (Ctx.E, NV & " = or.i8 " & To_String (Has_Valid_R) & ", " & Is_NE);
                              Min_C64 := To_Unbounded_String (ML);
                              Max_C64 := To_Unbounded_String (MH);
                              Has_Valid_R := To_Unbounded_String (NV);
                           end;
                        end if;
                     end Update_Named_Range;
                  begin
                  while not IS_EMPTY (Assocs) loop
                     POP (Assocs, Item);
                     if KIND (Item) = DN_ASSOC or else KIND (Item) = DN_NAMED then
                        declare
                           CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, Item));
                           Ch : TREE;
                        begin
                           while not IS_EMPTY (CS) loop
                              POP (CS, Ch);
                              if KIND (Ch) = DN_CHOICE_OTHERS then
                                 Has_Others2 := True;
                              elsif KIND (Ch) = DN_CHOICE_EXP then
                                 declare
                                    CE   : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Ch));
                                    CE_U : constant Boolean := Is_Unsigned_Scalar (CE.Ada_Type, To_String (CE.Pir_Type));
                                    C64  : constant String := Emit_Int_Convert (Ctx, To_String (CE.Reg), To_String (CE.Pir_Type), "i64", Is_Unsigned => CE_U);
                                    O64  : constant String := Next_Reg (Ctx.E, "aoff64");
                                    One1 : constant String := Next_Reg (Ctx.E, "ac1");
                                 begin
                                    Emit_Inst (Ctx.E, One1 & " = const.i8 1");
                                    Update_Named_Range (C64, C64, One1);
                                    if Ctx.Enable_Checks then
                                       -- Check choice lies in BASE array index subtype (c43211a) AND within destination buffer [Lo_Reg .. Hi_Reg]
                                       declare
                                          BTI_C : constant Type_Info := Get_Type_Info (Ctx, Subst_Base_Type (Ctx, Dst_Type));
                                       begin
                                          if Dim <= BTI_C.NDims and then not Is_Void_Tree (BTI_C.Dims (Dim).Idx_Type) then
                                             Emit_Range_Check (Ctx, C64, "i64", BTI_C.Dims (Dim).Idx_Type);
                                          end if;
                                       end;
                                       Emit_I64_Bounds_Check (Ctx, C64, To_String (Lo_Reg), To_String (Hi_Reg));
                                    end if;
                                    Emit_Inst (Ctx.E, O64 & " = sub.i64 " & C64 & ", " & To_String (Lo_Reg));
                                    Store_Elem_At (O64, D (AS_EXP, Item));
                                 end;
                              elsif KIND (Ch) = DN_CHOICE_RANGE then
                                 declare
                                    RT, RL, RH : Unbounded_String;
                                    L_B : constant String := Next_Label (Ctx.E, "ar_b");
                                    L_E : constant String := Next_Label (Ctx.E, "ar_e");
                                    IV  : constant String := Next_Reg (Ctx.E, "ari");
                                    L64, H64 : Unbounded_String;
                                    ChK : constant Unsigned_32 := Tree_Key (Ch);
                                 begin
                                    if Ctx.Saved_Type_Ranges.Contains (ChK) then
                                       declare
                                          SR : constant Saved_Range_Info := Ctx.Saved_Type_Ranges.Element (ChK);
                                       begin
                                          L64 := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), To_String (SR.Pir_Type), SR.Align, SR.Is_Global));
                                          H64 := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), To_String (SR.Pir_Type), SR.Align, SR.Is_Global));
                                          if To_String (SR.Pir_Type) /= "i64" then
                                             L64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L64), To_String (SR.Pir_Type), "i64"));
                                             H64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (H64), To_String (SR.Pir_Type), "i64"));
                                          end if;
                                       end;
                                    else
                                       Emit_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), RT, RL, RH);
                                       declare
                                          BTI_U : constant Type_Info := Get_Type_Info (Ctx, Subst_Base_Type (Ctx, Dst_Type));
                                          RU    : constant Boolean :=
                                            Dim <= BTI_U.NDims and then not Is_Void_Tree (BTI_U.Dims (Dim).Idx_Type)
                                            and then Is_Unsigned_Scalar (BTI_U.Dims (Dim).Idx_Type, To_String (RT));
                                       begin
                                          L64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RL), To_String (RT), "i64", Is_Unsigned => RU));
                                          H64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RH), To_String (RT), "i64", Is_Unsigned => RU));
                                       end;
                                    end if;
                                    declare
                                       NE_R : constant String := Next_Reg (Ctx.E, "acne");
                                    begin
                                       Emit_Inst (Ctx.E, NE_R & " = cmp_le_s.i64 " & To_String (L64) & ", " & To_String (H64));
                                       Update_Named_Range (To_String (L64), To_String (H64), NE_R);
                                    end;
                                    if Ctx.Enable_Checks then
                                       -- Non-null choice range must lie in BASE index subtype (c43211a) and within [Lo_Reg .. Hi_Reg] (c43206a)
                                       declare
                                          NE    : constant String := Next_Reg (Ctx.E, "arne");
                                          L_Chk : constant String := Next_Label (Ctx.E, "arc");
                                          L_Ok  : constant String := Next_Label (Ctx.E, "aro");
                                          B1    : constant String := Next_Reg (Ctx.E, "arb1");
                                          B2    : constant String := Next_Reg (Ctx.E, "arb2");
                                          Bad   : constant String := Next_Reg (Ctx.E, "arbd");
                                          BTI_C : constant Type_Info := Get_Type_Info (Ctx, Subst_Base_Type (Ctx, Dst_Type));
                                       begin
                                          Emit_Inst (Ctx.E, NE & " = cmp_le_s.i64 " & To_String (L64) & ", " & To_String (H64));
                                          Emit_Term (Ctx.E, "br " & NE & ", " & L_Chk & ", " & L_Ok);
                                          Emit_Label (Ctx.E, L_Chk);
                                          if Dim <= BTI_C.NDims and then not Is_Void_Tree (BTI_C.Dims (Dim).Idx_Type) then
                                             Emit_Range_Check (Ctx, To_String (L64), "i64", BTI_C.Dims (Dim).Idx_Type);
                                             Emit_Range_Check (Ctx, To_String (H64), "i64", BTI_C.Dims (Dim).Idx_Type);
                                          end if;
                                          Emit_Inst (Ctx.E, B1 & " = cmp_lt_s.i64 " & To_String (L64) & ", " & To_String (Lo_Reg));
                                          Emit_Inst (Ctx.E, B2 & " = cmp_gt_s.i64 " & To_String (H64) & ", " & To_String (Hi_Reg));
                                          Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                                          Emit_Check_Fail_If (Ctx, Bad);
                                          Emit_Term (Ctx.E, "jmp " & L_Ok);
                                          Emit_Label (Ctx.E, L_Ok);
                                       end;
                                    end if;
                                    if Check_Only then
                                       Check_Subagg_Bounds (D (AS_EXP, Item));
                                    else
                                    declare
                                       Empty_C : constant String := Next_Reg (Ctx.E, "are");
                                       Done_C  : constant String := Next_Reg (Ctx.E, "ard");
                                       L_S     : constant String := Next_Label (Ctx.E, "ars");
                                    begin
                                       Emit_Inst (Ctx.E, Empty_C & " = cmp_gt_s.i64 " & To_String (L64) & ", " & To_String (H64));
                                       if Dim < ND_Tot and then Ctx.Enable_Checks then
                                          -- P6-W5.2: Empty outer choice range still validates inner subaggregate bounds!
                                          declare
                                             L_EC : constant String := Next_Label (Ctx.E, "arec");
                                          begin
                                             Emit_Term (Ctx.E, "br " & Empty_C & ", " & L_EC & ", " & L_B & "(" & To_String (L64) & ")");
                                             Emit_Label (Ctx.E, L_EC);
                                             Check_Subagg_Bounds (D (AS_EXP, Item));
                                             Emit_Term (Ctx.E, "jmp " & L_E);
                                          end;
                                       else
                                          Emit_Term (Ctx.E, "br " & Empty_C & ", " & L_E & ", " & L_B & "(" & To_String (L64) & ")");
                                       end if;
                                       Emit_Label (Ctx.E, L_B, IV & ": i64");
                                       declare
                                          O64 : constant String := Next_Reg (Ctx.E, "aro64");
                                          Nx  : constant String := Next_Reg (Ctx.E, "arn");
                                       begin
                                          Emit_Inst (Ctx.E, O64 & " = sub.i64 " & IV & ", " & To_String (Lo_Reg));
                                          Store_Elem_At (O64, D (AS_EXP, Item));
                                          Emit_Inst (Ctx.E, Done_C & " = cmp_eq.i64 " & IV & ", " & To_String (H64));
                                          Emit_Term (Ctx.E, "br " & Done_C & ", " & L_E & ", " & L_S);
                                          Emit_Label (Ctx.E, L_S);
                                          Emit_Inst (Ctx.E, Nx & " = add.i64 " & IV & ", 1");
                                          Emit_Term (Ctx.E, "jmp " & L_B & "(" & Nx & ")");
                                       end;
                                       Emit_Label (Ctx.E, L_E);
                                    end;
                                    end if;
                                 end;
                              end if;
                           end loop;
                        end;
                     else
                        -- Positional element
                        Store_Elem_At (Img (Long_Long_Integer (Pos)), Item);
                        Pos := Pos + 1;
                     end if;
                  end loop;
                  -- In qualified/exact-bounds or multidimensional subaggregate (Dim > 1), named bounds MUST match [Lo_Reg .. Hi_Reg] (c43212a/c, c48009e/f);
                  -- otherwise named aggregate without OTHERS must at least match dimension length (c48009f CASE 2)!
                  if Ctx.Enable_Checks and then Has_Named_R and then not Has_Others2 then
                     if Exact_Bounds or else Dim > 1 then
                        declare
                           E1  : constant String := Next_Reg (Ctx.E, "aeb1");
                           E2  : constant String := Next_Reg (Ctx.E, "aeb2");
                           Bad : constant String := Next_Reg (Ctx.E, "aebb");
                        begin
                           Emit_Inst (Ctx.E, E1 & " = cmp_ne.i64 " & To_String (Min_C64) & ", " & To_String (Lo_Reg));
                           Emit_Inst (Ctx.E, E2 & " = cmp_ne.i64 " & To_String (Max_C64) & ", " & To_String (Hi_Reg));
                           Emit_Inst (Ctx.E, Bad & " = or.i8 " & E1 & ", " & E2);
                           Emit_Check_Fail_If (Ctx, Bad);
                        end;
                     else
                        declare
                           ALen : constant String := Emit_Dim_Len_I64 (Ctx, To_String (Min_C64), To_String (Max_C64));
                           DLen : constant String := Emit_Dim_Len_I64 (Ctx, To_String (Lo_Reg), To_String (Hi_Reg));
                           Mis  : constant String := Next_Reg (Ctx.E, "anmis");
                        begin
                           Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & ALen & ", " & DLen);
                           Emit_Check_Fail_If (Ctx, Mis);
                        end;
                     end if;
                  end if;
                  end;
               end Emit_Init_Array_Dim;
            begin
               if DTI.Is_Bit_Packed then
                  -- Zero-initialize packed buffer so unused padding bits in the tail byte are always 0
                  declare
                     Fs_Z, Ls_Z : Str_Array_4;
                     Tot_Z, Byt_Z : Unbounded_String;
                  begin
                     for D_I in 1 .. ND_Tot loop
                        Get_Dim_Lo_Hi (D_I, Fs_Z (D_I), Ls_Z (D_I));
                     end loop;
                     Emit_Array_Byte_Size_I64 (Ctx, Fs_Z, Ls_Z, ND_Tot, 1, Tot_Z, Byt_Z, Is_Bit_Packed => True);
                     Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & To_String (Byt_Z) & ", align 1");
                  end;
               end if;
               Emit_Init_Array_Dim (Dst_Ptr, Init_Node, 1);
            end;
            return;
         else
            return;
         end if;
      end if;

      -- General composite expression copy
      declare
         Src : constant Expr_Val := Emit_Expr (Ctx, Init_Node, Dst_Type);
      begin
         if Ctx.Enable_Checks and then DTI.Kind = TK_Constrained_Array then
            declare
               ND_A : constant Natural := Natural'Max (1, Natural'Min (DTI.NDims, Max_Array_Dims));
               Tgt  : Expr_Val;
            begin
               Tgt.Kind := EK_Slice; Tgt.Ada_Type := Dst_Type; Tgt.NDims := ND_A;
               for D_I in 1 .. ND_A loop
                  if Length (Dst_Firsts (D_I)) > 0 then
                     Tgt.First_Regs (D_I) := Dst_Firsts (D_I);
                     Tgt.Last_Regs (D_I)  := Dst_Lasts (D_I);
                  else
                     Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, Tgt.First_Regs (D_I), Tgt.Last_Regs (D_I));
                  end if;
               end loop;
               if Exact_Bounds then
                  declare
                     SV_W : constant Array_View := Resolve_Array_View (Ctx, Src);
                  begin
                     Emit_Exact_Bounds_Check (Ctx, SV_W.Firsts, SV_W.Lasts, Tgt.First_Regs, Tgt.Last_Regs, ND_A);
                  end;
               else
                  Emit_Array_Length_Check (Ctx, Tgt, Src, ND_A);
               end if;
            end;
         end if;
         Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align => Max_Align);
      end;
   end Emit_Init_Composite;

   -- P3-6.2 / P4: Resolve the most-derived DN_ENUMERATION carrying custom SM_REP codes
   -- (walking SM_BASE_TYPE without jumping over derived types' own overriding rep clauses,
   -- then walking SM_DERIVED only when no explicit SM_REP exists on the derived type).
   function Find_Enum_Rep_Type (Ctx : Context; T : TREE) return TREE is
      Cur : TREE := Base_Of_Type (Ctx, T);
      LS  : TREE;
      EL  : SEQ_TYPE;
      Lit : TREE;
   begin
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Cur) or else KIND (Cur) /= DN_ENUMERATION;
         LS := D (SM_LITERAL_S, Cur);
         if not Is_Void_Tree (LS) then
            declare
               Any_Rep   : Boolean := False;
               Non_Ident : Boolean := False;
            begin
               EL := LIST (LS);
               while not IS_EMPTY (EL) loop
                  POP (EL, Lit);
                  if Has_Static_Val (D (SM_REP, Lit)) then
                     Any_Rep := True;
                     if Eval_Int64 (D (SM_REP, Lit)) /= Integer_64 (DI (SM_POS, Lit)) then
                        Non_Ident := True;
                     end if;
                  end if;
               end loop;
               if Non_Ident then
                  return Cur;
               elsif Any_Rep then
                  -- Explicit rep clause on this derived type overrides parent back to identity
                  return CONST_VOID;
               end if;
            end;
         end if;
         declare
            Next_E : constant TREE := Base_Of_Type (Ctx, D (SM_DERIVED, Cur));
         begin
            exit when Is_Void_Tree (Next_E) or else Next_E = Cur;
            Cur := Next_E;
         end;
      end loop;
      return CONST_VOID;
   end Find_Enum_Rep_Type;

   function Enum_Rep_Has_Negative (BT : TREE) return Boolean is
      LS  : TREE;
      EL  : SEQ_TYPE;
      Lit : TREE;
   begin
      if Is_Void_Tree (BT) or else KIND (BT) /= DN_ENUMERATION then
         return False;
      end if;
      LS := D (SM_LITERAL_S, BT);
      if Is_Void_Tree (LS) then return False; end if;
      EL := LIST (LS);
      while not IS_EMPTY (EL) loop
         POP (EL, Lit);
         if Has_Static_Val (D (SM_REP, Lit)) and then Eval_Int64 (D (SM_REP, Lit)) < 0 then
            return True;
         end if;
      end loop;
      return False;
   end Enum_Rep_Has_Negative;

   function Emit_Enum_Rep_Table (Ctx : in out Context; BT : TREE; Count : out Natural) return String is
      Sym : constant String := "@ada_erep_" & Tree_Key_Str (BT);
      EL  : SEQ_TYPE := LIST (D (SM_LITERAL_S, BT));
      Lit : TREE;
      Buf : Unbounded_String;
      N   : Natural := 0;
   begin
      while not IS_EMPTY (EL) loop
         POP (EL, Lit);
         declare
            RV : constant TREE := D (SM_REP, Lit);
            IV : constant Integer_64 :=
              (if Has_Static_Val (RV) then Eval_Int64 (RV)
               else Integer_64 (DI (SM_POS, Lit)));
            UV : Unsigned_64 :=
              (if IV >= 0 then Unsigned_64 (IV)
               else Unsigned_64'Mod (IV));
         begin
            for Bk in 0 .. 7 loop
               if N > 0 or else Bk > 0 then Append (Buf, ", "); end if;
               Append (Buf, Img (Natural (UV and 16#FF#)));
               UV := Shift_Right (UV, 8);
            end loop;
            N := N + 1;
         end;
      end loop;
      Count := N;
      Add_Data_Decl (Ctx.E, Sym, Sym & " = data align 8 { " & To_String (Buf) & " }");
      return Sym;
   end Emit_Enum_Rep_Table;

   function Emit_Enum_Pos_To_Rep_I64
     (Ctx    : in out Context;
      BT     : TREE;
      Val_R  : String;
      Pir_Ty : String) return String
   is
      Cnt : Natural := 0;
      Tbl : constant String := Emit_Enum_Rep_Table (Ctx, BT, Cnt);
      P64 : constant String := Emit_Int_Convert (Ctx, Val_R, Pir_Ty, "i64", Is_Unsigned => True);
      TA  : constant String := Next_Reg (Ctx.E, "erpt");
      Off : constant String := Next_Reg (Ctx.E, "erpo");
      EP  : constant String := Next_Reg (Ctx.E, "erpp");
      RV  : constant String := Next_Reg (Ctx.E, "erpv");
   begin
      pragma Unreferenced (Cnt);
      Emit_Inst (Ctx.E, TA & " = addr " & Tbl);
      Emit_Inst (Ctx.E, Off & " = mul.i64 " & P64 & ", 8 [unsafe_s]");
      Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & TA & ", " & Off & " [inbounds]");
      Emit_Inst (Ctx.E, RV & " = load.i64 " & EP & ", align 8");
      return RV;
   end Emit_Enum_Pos_To_Rep_I64;

   function Emit_Enum_Rep_I64_To_Pos
     (Ctx     : in out Context;
      BT      : TREE;
      Rep_I64 : String) return String
   is
      Cnt  : Natural := 0;
      Tbl  : constant String := Emit_Enum_Rep_Table (Ctx, BT, Cnt);
      TA   : constant String := Next_Reg (Ctx.E, "er2t");
      L_H  : constant String := Next_Label (Ctx.E, "er2_h");
      L_B  : constant String := Next_Label (Ctx.E, "er2_b");
      L_N  : constant String := Next_Label (Ctx.E, "er2_n");
      L_D  : constant String := Next_Label (Ctx.E, "er2_d");
      IR   : constant String := Next_Reg (Ctx.E, "er2i");
      Cnd  : constant String := Next_Reg (Ctx.E, "er2c");
      Off  : constant String := Next_Reg (Ctx.E, "er2o");
      EP   : constant String := Next_Reg (Ctx.E, "er2p");
      CV   : constant String := Next_Reg (Ctx.E, "er2v");
      Eq   : constant String := Next_Reg (Ctx.E, "er2e");
      Nx   : constant String := Next_Reg (Ctx.E, "er2x");
      PosR : constant String := Next_Reg (Ctx.E, "er2r");
   begin
      Emit_Inst (Ctx.E, TA & " = addr " & Tbl);
      Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
      Emit_Label (Ctx.E, L_H, IR & ": i64");
      Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & Img (Cnt));
      Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_D & "(0)");
      Emit_Label (Ctx.E, L_B);
      Emit_Inst (Ctx.E, Off & " = mul.i64 " & IR & ", 8 [unsafe_s]");
      Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & TA & ", " & Off & " [inbounds]");
      Emit_Inst (Ctx.E, CV & " = load.i64 " & EP & ", align 8");
      Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & CV & ", " & Rep_I64);
      Emit_Term (Ctx.E, "br " & Eq & ", " & L_D & "(" & IR & "), " & L_N);
      Emit_Label (Ctx.E, L_N);
      Emit_Inst (Ctx.E, Nx & " = add.i64 " & IR & ", 1 [unsafe_s]");
      Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nx & ")");
      Emit_Label (Ctx.E, L_D, PosR & ": i64");
      return PosR;
   end Emit_Enum_Rep_I64_To_Pos;

   -- P3-6.3: Shared variant discriminant check for record component access (including bitfield load/store/out!)
   procedure Emit_Variant_Check_For_Field
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_T     : TREE;
      Field_Def : TREE;
      Use_CK    : Unsigned_32)
   is
      Base_R     : constant TREE := Subst_Base_Type (Ctx, Rec_T);
      RTI        : constant Type_Info := Get_Type_Info (Ctx, Base_R);
      Target_Def : constant TREE := Canonical_Def (Field_Def);

      function Comp_List_Contains (CL : TREE) return Boolean is
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then return False; end if;
         if not Is_Void_Tree (D (AS_DECL_S, CL)) then
            declare
               DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
               DI : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, DI);
                  if KIND (DI) = DN_VARIABLE_DECL then
                     declare
                        NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DI));
                        ID : TREE;
                     begin
                        while not IS_EMPTY (NS) loop
                           POP (NS, ID);
                           if Canonical_Def (ID) = Target_Def or else Tree_Key (ID) = Use_CK then
                              return True;
                           end if;
                        end loop;
                     end;
                  end if;
               end loop;
            end;
         end if;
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
                  while not IS_EMPTY (VL) loop
                     POP (VL, VN);
                     if KIND (VN) = DN_VARIANT and then Comp_List_Contains (D (AS_COMP_LIST, VN)) then
                        return True;
                     end if;
                  end loop;
               end;
            end if;
         end;
         return False;
      end Comp_List_Contains;

      procedure Check_Variant_Chain (CL : TREE) is
         VP : TREE;
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then return; end if;
         VP := D (AS_VARIANT_PART, CL);
         if Is_Void_Tree (VP) or else KIND (VP) /= DN_VARIANT_PART or else Is_Void_Tree (D (AS_VARIANT_S, VP)) then
            return;
         end if;
         declare
            D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
            DK    : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, D_Def);
         begin
            if not Ctx.Fields.Contains (DK) then return; end if;
            declare
               DFE   : constant Field_Entry := Ctx.Fields.Element (DK);
               DT_A  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
               DTI_D : constant Type_Info := Get_Type_Info (Ctx, DT_A);
               DV64  : constant String := Emit_Load_Field_I64 (Ctx, Rec_Ptr, To_String (RTI.Pir_Type), DFE, DT_A, DTI_D);
               VL2   : SEQ_TYPE := LIST (D (AS_VARIANT_S, VP));
               VN2   : TREE;
               Matched_V : TREE := CONST_VOID;
               Is_Others_V : Boolean := False;
               Other_Cond : Unbounded_String;
            begin
               while not IS_EMPTY (VL2) loop
                  POP (VL2, VN2);
                  if KIND (VN2) = DN_VARIANT then
                     if Comp_List_Contains (D (AS_COMP_LIST, VN2)) then
                        Matched_V := VN2;
                        declare
                           CS : SEQ_TYPE := LIST (D (AS_CHOICE_S, VN2));
                           Ch : TREE;
                        begin
                           while not IS_EMPTY (CS) loop
                              POP (CS, Ch);
                              if KIND (Ch) = DN_CHOICE_OTHERS then Is_Others_V := True; end if;
                           end loop;
                        end;
                     else
                        declare
                           Dummy_Ot : Boolean := False;
                           OC : constant String := Emit_Variant_Choice_Match (Ctx, DV64, DT_A, D (AS_CHOICE_S, VN2), Dummy_Ot);
                        begin
                           pragma Unreferenced (Dummy_Ot);
                           if OC'Length > 0 then
                              if Length (Other_Cond) = 0 then Other_Cond := To_Unbounded_String (OC);
                              else
                                 declare
                                    O2 : constant String := Next_Reg (Ctx.E, "vcoo");
                                 begin
                                    Emit_Inst (Ctx.E, O2 & " = or.i8 " & To_String (Other_Cond) & ", " & OC);
                                    Other_Cond := To_Unbounded_String (O2);
                                 end;
                              end if;
                           end if;
                        end;
                     end if;
                  end if;
               end loop;
               if not Is_Void_Tree (Matched_V) then
                  if Is_Others_V then
                     if Length (Other_Cond) > 0 then
                        Emit_Check_Fail_If (Ctx, To_String (Other_Cond));
                     end if;
                  else
                     declare
                        Dummy_Ot : Boolean := False;
                        MC : constant String := Emit_Variant_Choice_Match (Ctx, DV64, DT_A, D (AS_CHOICE_S, Matched_V), Dummy_Ot);
                     begin
                        pragma Unreferenced (Dummy_Ot);
                        if MC'Length > 0 then
                           declare
                              Bad : constant String := Next_Reg (Ctx.E, "vcbd");
                           begin
                              Emit_Inst (Ctx.E, Bad & " = xor.i8 " & MC & ", 1");
                              Emit_Check_Fail_If (Ctx, Bad);
                           end;
                        end if;
                     end;
                  end if;
                  Check_Variant_Chain (D (AS_COMP_LIST, Matched_V));
               end if;
            end;
         end;
      end Check_Variant_Chain;
   begin
      if not Ctx.Enable_Checks then return; end if;
      if not Is_Void_Tree (Base_R) and then KIND (Base_R) = DN_RECORD then
         Check_Variant_Chain (D (SM_COMP_LIST, Base_R));
      end if;
   end Emit_Variant_Check_For_Field;

   function Emit_Bitfield_Load
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      FE        : Field_Entry;
      Comp_Type : TREE) return String
   is
      TI          : constant Type_Info := Get_Type_Info (Ctx, Comp_Type);
      BT_Comp     : constant TREE := Find_Enum_Rep_Type (Ctx, Comp_Type);
      Has_ERep    : constant Boolean := not Is_Void_Tree (BT_Comp);
      Eff_Bits    : constant Natural := Natural'Min (FE.Bit_Size, 64);
      Total_Bytes : constant Natural := (FE.Bit_Offset + Eff_Bits + 7) / 8;
      Low_Bytes   : constant Natural := Natural'Min (8, Total_Bytes);
      Acc         : Unbounded_String;
      Sh_R        : Unbounded_String;
      Masked      : Unbounded_String;
      Is_Sig      : Boolean := False;
   begin
      declare
         RT_C : constant TREE := Subst_Resolve_Type (Ctx, Comp_Type);
      begin
         if Is_Integer_Type (RT_C) then
            declare
               Rng    : constant TREE := (if not Is_Void_Tree (RT_C) and then KIND (RT_C) = DN_INTEGER then D (SM_RANGE, RT_C) else CONST_VOID);
               Lo, Hi : Integer_64;
            begin
               if Try_Get_Static_Discrete_Range (Ctx, Rng, Lo, Hi) then
                  Is_Sig := Lo < 0;
               else
                  Is_Sig := not Is_Unsigned_Scalar (RT_C, Pir_Scalar_Type (RT_C));
               end if;
            end;
         elsif Is_Fixed_Type (RT_C) then
            -- P3-6.1: Sign-extend fixed-point bitfields ONLY when the subtype's lower bound is negative!
            declare
               Rng : constant TREE := (if not Is_Void_Tree (RT_C) and then KIND (RT_C) = DN_FIXED then D (SM_RANGE, RT_C) else CONST_VOID);
            begin
               if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE
                 and then Has_Static_Val (Safe_SM_Value (D (AS_EXP1, Rng)))
               then
                  Is_Sig := Eval_Float64 (Safe_SM_Value (D (AS_EXP1, Rng))) < 0.0;
               else
                  Is_Sig := True;
               end if;
            end;
         elsif Has_ERep then
            -- P3-6.2: Sign-extend enum bitfield if its SM_REP codes include negative values!
            Is_Sig := Enum_Rep_Has_Negative (BT_Comp);
         end if;
      end;
      for K in 0 .. Low_Bytes - 1 loop
         declare
            Off_R : constant String := Next_Reg (Ctx.E, "bfo");
            BP    : constant String := Next_Reg (Ctx.E, "bfp");
            BV    : constant String := Next_Reg (Ctx.E, "bfv");
            B64   : constant String := Next_Reg (Ctx.E, "bf6");
            ShV   : Unbounded_String := To_Unbounded_String (B64);
         begin
            Emit_Inst (Ctx.E, Off_R & " = const.i64 " & Img (FE.Byte_Offset + K));
            Emit_Inst (Ctx.E, BP & " = ptr_add.i64 " & Rec_Ptr & ", " & Off_R & " [inbounds]");
            Emit_Inst (Ctx.E, BV & " = load.i8 " & BP & ", align 1");
            Emit_Inst (Ctx.E, B64 & " = zext.i64 " & BV);
            if K > 0 then
               declare
                  SR : constant String := Next_Reg (Ctx.E, "bfs");
               begin
                  Emit_Inst (Ctx.E, SR & " = shl.i64 " & B64 & ", " & Img (K * 8));
                  ShV := To_Unbounded_String (SR);
               end;
            end if;
            if K = 0 then
               Acc := ShV;
            else
               declare
                  OR_R : constant String := Next_Reg (Ctx.E, "bfr");
               begin
                  Emit_Inst (Ctx.E, OR_R & " = or.i64 " & To_String (Acc) & ", " & To_String (ShV));
                  Acc := To_Unbounded_String (OR_R);
               end;
            end if;
         end;
      end loop;
      if FE.Bit_Offset > 0 then
         declare
            SR : constant String := Next_Reg (Ctx.E, "bfrsh");
         begin
            Emit_Inst (Ctx.E, SR & " = shr.i64 " & To_String (Acc) & ", " & Img (FE.Bit_Offset));
            Sh_R := To_Unbounded_String (SR);
         end;
         -- Handle 9th byte when Bit_Offset + Bit_Size > 64 (e.g., 64-bit bitfield at non-zero bit offset!)
         if Total_Bytes > 8 then
            declare
               Off9 : constant String := Next_Reg (Ctx.E, "bfo9");
               BP9  : constant String := Next_Reg (Ctx.E, "bfp9");
               BV9  : constant String := Next_Reg (Ctx.E, "bfv9");
               B649 : constant String := Next_Reg (Ctx.E, "bf69");
               SH9  : constant String := Next_Reg (Ctx.E, "bfs9");
               OR9  : constant String := Next_Reg (Ctx.E, "bfr9");
            begin
               Emit_Inst (Ctx.E, Off9 & " = const.i64 " & Img (FE.Byte_Offset + 8));
               Emit_Inst (Ctx.E, BP9 & " = ptr_add.i64 " & Rec_Ptr & ", " & Off9 & " [inbounds]");
               Emit_Inst (Ctx.E, BV9 & " = load.i8 " & BP9 & ", align 1");
               Emit_Inst (Ctx.E, B649 & " = zext.i64 " & BV9);
               Emit_Inst (Ctx.E, SH9 & " = shl.i64 " & B649 & ", " & Img (64 - FE.Bit_Offset));
               Emit_Inst (Ctx.E, OR9 & " = or.i64 " & To_String (Sh_R) & ", " & SH9);
               Sh_R := To_Unbounded_String (OR9);
            end;
         end if;
      else
         Sh_R := Acc;
      end if;
      if FE.Bit_Size < 64 then
         if Is_Sig then
            declare
               L_Sh : constant String := Next_Reg (Ctx.E, "bfsl");
               R_Sh : constant String := Next_Reg (Ctx.E, "bfsr");
               Rem_B : constant Natural := 64 - FE.Bit_Size;
            begin
               Emit_Inst (Ctx.E, L_Sh & " = shl.i64 " & To_String (Sh_R) & ", " & Img (Rem_B));
               Emit_Inst (Ctx.E, R_Sh & " = sar.i64 " & L_Sh & ", " & Img (Rem_B));
               Masked := To_Unbounded_String (R_Sh);
            end;
         else
            declare
               M_Val : constant Unsigned_64 := Shift_Left (Unsigned_64 (1), FE.Bit_Size) - 1;
               MR    : constant String := Next_Reg (Ctx.E, "bfm");
               AR    : constant String := Next_Reg (Ctx.E, "bfa");
            begin
               Emit_Inst (Ctx.E, MR & " = const.i64 " & Img (Long_Long_Integer (M_Val)));
               Emit_Inst (Ctx.E, AR & " = and.i64 " & To_String (Sh_R) & ", " & MR);
               Masked := To_Unbounded_String (AR);
            end;
         end if;
      else
         Masked := Sh_R;
      end if;
      if Has_ERep then
         -- P3-6.2: Map extracted representation code back to enumeration position!
         declare
            Pos64 : constant String := Emit_Enum_Rep_I64_To_Pos (Ctx, BT_Comp, To_String (Masked));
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
   end Emit_Bitfield_Load;

   procedure Emit_Bitfield_Store
     (Ctx          : in out Context;
      Rec_Ptr      : String;
      FE           : Field_Entry;
      Val_Reg      : String;
      Val_Pir_Type : String;
      Comp_Type    : TREE)
   is
      BT_Comp     : constant TREE := Find_Enum_Rep_Type (Ctx, Comp_Type);
      Has_ERep    : constant Boolean := not Is_Void_Tree (BT_Comp);
      Eff_Bits    : constant Natural := Natural'Min (FE.Bit_Size, 64);
      Total_Bytes : constant Natural := (FE.Bit_Offset + Eff_Bits + 7) / 8;
      Full_Bytes  : constant Natural := (FE.Bit_Offset + FE.Bit_Size + 7) / 8;
      N_Bytes     : constant Natural := Natural'Min (8, Total_Bytes);
      V64         : Unbounded_String;
      Shifted     : Unbounded_String;
   begin
      if Has_ERep then
         -- P3-6.2: Map enumeration position -> representation code before packing into bitfield!
         V64 := To_Unbounded_String (Emit_Enum_Pos_To_Rep_I64 (Ctx, BT_Comp, Val_Reg, Val_Pir_Type));
      elsif Val_Pir_Type = "f32" then
         declare
            I32 : constant String := Next_Reg (Ctx.E, "bsi32");
            I64 : constant String := Next_Reg (Ctx.E, "bsi64");
         begin
            Emit_Inst (Ctx.E, I32 & " = bitcast.i32 " & Val_Reg);
            Emit_Inst (Ctx.E, I64 & " = zext.i64 " & I32);
            V64 := To_Unbounded_String (I64);
         end;
      elsif Val_Pir_Type = "f64" then
         declare
            I64 : constant String := Next_Reg (Ctx.E, "bsi64");
         begin
            Emit_Inst (Ctx.E, I64 & " = bitcast.i64 " & Val_Reg);
            V64 := To_Unbounded_String (I64);
         end;
      elsif Val_Pir_Type = "ptr" then
         declare
            I64 : constant String := Next_Reg (Ctx.E, "bsp64");
         begin
            Emit_Inst (Ctx.E, I64 & " = ptrtoint.i64 " & Val_Reg);
            V64 := To_Unbounded_String (I64);
         end;
      else
         V64 := To_Unbounded_String (Emit_Int_Convert (Ctx, Val_Reg, Val_Pir_Type, "i64",
           Is_Unsigned => Is_Unsigned_Scalar (Comp_Type, Val_Pir_Type)));
      end if;
      if FE.Bit_Size < 64 then
         declare
            M_Val : constant Unsigned_64 := Shift_Left (Unsigned_64 (1), FE.Bit_Size) - 1;
            MR    : constant String := Next_Reg (Ctx.E, "bsm");
            AR    : constant String := Next_Reg (Ctx.E, "bsa");
         begin
            Emit_Inst (Ctx.E, MR & " = const.i64 " & Img (Long_Long_Integer (M_Val)));
            Emit_Inst (Ctx.E, AR & " = and.i64 " & To_String (V64) & ", " & MR);
            V64 := To_Unbounded_String (AR);
         end;
      end if;
      if FE.Bit_Offset > 0 then
         declare
            SR : constant String := Next_Reg (Ctx.E, "bssh");
         begin
            Emit_Inst (Ctx.E, SR & " = shl.i64 " & To_String (V64) & ", " & Img (FE.Bit_Offset));
            Shifted := To_Unbounded_String (SR);
         end;
      else
         Shifted := V64;
      end if;
      for K in 0 .. N_Bytes - 1 loop
         declare
            Lo_In_Byte : constant Natural := (if K = 0 then FE.Bit_Offset else 0);
            End_Tot    : constant Natural := FE.Bit_Offset + FE.Bit_Size;
            Hi_In_Byte : constant Natural := Natural'Min (8, End_Tot - K * 8);
            Bits_Here  : constant Natural := Hi_In_Byte - Lo_In_Byte;
            Byte_Mask  : constant Natural := Natural (Shift_Left (Shift_Left (Unsigned_64 (1), Bits_Here) - 1, Lo_In_Byte));
            Off_R      : constant String := Next_Reg (Ctx.E, "bso");
            BP         : constant String := Next_Reg (Ctx.E, "bsp");
            Byte_Val   : Unbounded_String;
         begin
            Emit_Inst (Ctx.E, Off_R & " = const.i64 " & Img (FE.Byte_Offset + K));
            Emit_Inst (Ctx.E, BP & " = ptr_add.i64 " & Rec_Ptr & ", " & Off_R & " [inbounds]");
            if K > 0 then
               declare
                  RSh : constant String := Next_Reg (Ctx.E, "bsr");
                  Tr  : constant String := Next_Reg (Ctx.E, "bst");
               begin
                  Emit_Inst (Ctx.E, RSh & " = shr.i64 " & To_String (Shifted) & ", " & Img (K * 8));
                  Emit_Inst (Ctx.E, Tr & " = trunc.i8 " & RSh);
                  Byte_Val := To_Unbounded_String (Tr);
               end;
            else
               declare
                  Tr : constant String := Next_Reg (Ctx.E, "bst");
               begin
                  Emit_Inst (Ctx.E, Tr & " = trunc.i8 " & To_String (Shifted));
                  Byte_Val := To_Unbounded_String (Tr);
               end;
            end if;
            if Byte_Mask = 255 then
               Emit_Inst (Ctx.E, "store.i8 " & To_String (Byte_Val) & ", " & BP & ", align 1");
            else
               declare
                  Old_B : constant String := Next_Reg (Ctx.E, "bsol");
                  Clr_M : constant Natural := 255 - Byte_Mask;
                  Cl_B  : constant String := Next_Reg (Ctx.E, "bscl");
                  New_B : constant String := Next_Reg (Ctx.E, "bsnw");
                  An_B  : constant String := Next_Reg (Ctx.E, "bsan");
               begin
                  Emit_Inst (Ctx.E, Old_B & " = load.i8 " & BP & ", align 1");
                  Emit_Inst (Ctx.E, Cl_B & " = and.i8 " & Old_B & ", " & Img (Clr_M));
                  Emit_Inst (Ctx.E, An_B & " = and.i8 " & To_String (Byte_Val) & ", " & Img (Byte_Mask));
                  Emit_Inst (Ctx.E, New_B & " = or.i8 " & Cl_B & ", " & An_B);
                  Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & BP & ", align 1");
               end;
            end if;
         end;
      end loop;
      -- Handle 9th byte when Bit_Offset + Eff_Bits > 64 (e.g., 64-bit bitfield at non-zero bit offset!)
      if Total_Bytes > 8 and then FE.Bit_Offset > 0 then
         declare
            Bits_9    : constant Natural := (FE.Bit_Offset + Eff_Bits) - 64;
            Byte_Mask : constant Natural := Natural (Shift_Left (Unsigned_64 (1), Bits_9) - 1);
            Off9      : constant String := Next_Reg (Ctx.E, "bso9");
            BP9       : constant String := Next_Reg (Ctx.E, "bsp9");
            RSh9      : constant String := Next_Reg (Ctx.E, "bsr9");
            Tr9       : constant String := Next_Reg (Ctx.E, "bst9");
            Old_B     : constant String := Next_Reg (Ctx.E, "bsol9");
            Clr_M     : constant Natural := 255 - Byte_Mask;
            Cl_B      : constant String := Next_Reg (Ctx.E, "bscl9");
            An_B      : constant String := Next_Reg (Ctx.E, "bsan9");
            New_B     : constant String := Next_Reg (Ctx.E, "bsnw9");
         begin
            Emit_Inst (Ctx.E, Off9 & " = const.i64 " & Img (FE.Byte_Offset + 8));
            Emit_Inst (Ctx.E, BP9 & " = ptr_add.i64 " & Rec_Ptr & ", " & Off9 & " [inbounds]");
            Emit_Inst (Ctx.E, RSh9 & " = shr.i64 " & To_String (V64) & ", " & Img (64 - FE.Bit_Offset));
            Emit_Inst (Ctx.E, Tr9 & " = trunc.i8 " & RSh9);
            if Byte_Mask = 255 then
               Emit_Inst (Ctx.E, "store.i8 " & Tr9 & ", " & BP9 & ", align 1");
            else
               Emit_Inst (Ctx.E, Old_B & " = load.i8 " & BP9 & ", align 1");
               Emit_Inst (Ctx.E, Cl_B & " = and.i8 " & Old_B & ", " & Img (Clr_M));
               Emit_Inst (Ctx.E, An_B & " = and.i8 " & Tr9 & ", " & Img (Byte_Mask));
               Emit_Inst (Ctx.E, New_B & " = or.i8 " & Cl_B & ", " & An_B);
               Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & BP9 & ", align 1");
            end if;
         end;
      end if;
      -- 13_1_5-03: Zero/sign-extend upper bits (> 64) for wide scalar bitfields without clobbering adjacent bits
      if FE.Bit_Size > 64 then
         declare
            Is_Sig_W  : constant Boolean := not Is_Unsigned_Scalar (Comp_Type, Val_Pir_Type);
            Fill_Byte : Unbounded_String;
            Start_Bit : constant Natural := FE.Bit_Offset + 64;
            End_Bit   : constant Natural := FE.Bit_Offset + FE.Bit_Size;
         begin
            if Is_Sig_W then
               declare
                  SB64 : constant String := Next_Reg (Ctx.E, "bsws");
                  SB8  : constant String := Next_Reg (Ctx.E, "bsw8");
               begin
                  Emit_Inst (Ctx.E, SB64 & " = sar.i64 " & To_String (V64) & ", 63");
                  Emit_Inst (Ctx.E, SB8 & " = trunc.i8 " & SB64);
                  Fill_Byte := To_Unbounded_String (SB8);
               end;
            else
               declare
                  Z8 : constant String := Next_Reg (Ctx.E, "bswz");
               begin
                  Emit_Inst (Ctx.E, Z8 & " = const.i8 0");
                  Fill_Byte := To_Unbounded_String (Z8);
               end;
            end if;
            for K in Start_Bit / 8 .. Full_Bytes - 1 loop
               declare
                  Lo_B : constant Natural := (if K * 8 < Start_Bit then Start_Bit - K * 8 else 0);
                  Hi_B : constant Natural := Natural'Min (8, End_Bit - K * 8);
                  Bits_H : constant Natural := Hi_B - Lo_B;
                  BMask  : constant Natural := Natural (Shift_Left (Shift_Left (Unsigned_64 (1), Bits_H) - 1, Lo_B));
                  Off_W  : constant String := Next_Reg (Ctx.E, "bswo");
                  BP_W   : constant String := Next_Reg (Ctx.E, "bswp");
               begin
                  Emit_Inst (Ctx.E, Off_W & " = const.i64 " & Img (FE.Byte_Offset + K));
                  Emit_Inst (Ctx.E, BP_W & " = ptr_add.i64 " & Rec_Ptr & ", " & Off_W & " [inbounds]");
                  if BMask = 255 then
                     Emit_Inst (Ctx.E, "store.i8 " & To_String (Fill_Byte) & ", " & BP_W & ", align 1");
                  else
                     declare
                        Old_B : constant String := Next_Reg (Ctx.E, "bswol");
                        Clr_M : constant Natural := 255 - BMask;
                        Cl_B  : constant String := Next_Reg (Ctx.E, "bswcl");
                        An_B  : constant String := Next_Reg (Ctx.E, "bswan");
                        New_B : constant String := Next_Reg (Ctx.E, "bswnw");
                     begin
                        Emit_Inst (Ctx.E, Old_B & " = load.i8 " & BP_W & ", align 1");
                        Emit_Inst (Ctx.E, Cl_B & " = and.i8 " & Old_B & ", " & Img (Clr_M));
                        Emit_Inst (Ctx.E, An_B & " = and.i8 " & To_String (Fill_Byte) & ", " & Img (BMask));
                        Emit_Inst (Ctx.E, New_B & " = or.i8 " & Cl_B & ", " & An_B);
                        Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & BP_W & ", align 1");
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;
   end Emit_Bitfield_Store;

   -- P3-6.7: Field-by-field change-of-representation copy between two record buffers (LRM 13.6)
   function Emit_Field_Addr
     (Ctx     : in out Context;
      Rec_Ptr : String;
      Rec_Pir : String;
      FE      : Field_Entry;
      Prefix  : String := "fp") return String
   is
      FP : constant String := Next_Reg (Ctx.E, Prefix);
   begin
      if FE.In_Union or else FE.Has_Explicit_Offset then
         declare
            Off_R : constant String := Next_Reg (Ctx.E, Prefix & "o");
         begin
            Emit_Inst (Ctx.E, Off_R & " = const.i64 " & Img (FE.Byte_Offset));
            Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Rec_Ptr & ", " & Off_R & " [inbounds]");
         end;
      else
         Emit_Inst (Ctx.E, FP & " = field_ptr " & Rec_Pir & ", " & Rec_Ptr & ", " & Img (FE.Field_Idx));
      end if;
      return FP;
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
      if Uses_Bitfield_Access (Ctx, FE, Comp_Type) then
         return Emit_Bitfield_Load (Ctx, Rec_Ptr, FE, Comp_Type);
      end if;
      declare
         FP : constant String := Emit_Field_Addr (Ctx, Rec_Ptr, Rec_Pir, FE, Prefix & "p");
         FV : constant String := Next_Reg (Ctx.E, Prefix);
         Al : constant Natural := Natural'Max (1, Natural'Min (Max_Align, Explicit_Field_Align (FE, Comp_TI.Align)));
      begin
         Emit_Inst (Ctx.E, FV & " = load." & To_String (Comp_TI.Pir_Type) & " " & FP & ", align " & Img (Al));
         return Emit_Mem_Decode_Scalar (Ctx, FV, To_String (Comp_TI.Pir_Type), Comp_Type);
      end;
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
      if Uses_Bitfield_Access (Ctx, FE, Comp_Type) then
         Emit_Bitfield_Store (Ctx, Rec_Ptr, FE, Val_Reg, To_String (Comp_TI.Pir_Type), Comp_Type);
      else
         declare
            FP  : constant String := Emit_Field_Addr (Ctx, Rec_Ptr, Rec_Pir, FE, "fsp");
            Al  : constant Natural := Natural'Max (1, Natural'Min (Max_Align, Explicit_Field_Align (FE, Comp_TI.Align)));
            MVR : constant String := Emit_Mem_Encode_Scalar (Ctx, Val_Reg, To_String (Comp_TI.Pir_Type), Comp_Type);
         begin
            Emit_Inst (Ctx.E, "store." & To_String (Comp_TI.Pir_Type) & " " & MVR & ", " & FP & ", align " & Img (Al));
         end;
      end if;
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
      PT : constant String := To_String (Comp_TI.Pir_Type);
      FV : constant String := Emit_Load_Field_Scalar (Ctx, Rec_Ptr, Rec_Pir, FE, Comp_Type, Comp_TI, "dv", Max_Align);
   begin
      return Emit_Int_Convert (Ctx, FV, PT, "i64", Is_Unsigned => Is_Unsigned_Scalar (Comp_Type, PT));
   end Emit_Load_Field_I64;

   function Emit_Variant_Choice_Match
     (Ctx       : in out Context;
      DV64      : String;
      Disc_Type : TREE;
      Choice_S  : TREE;
      Is_Others : out Boolean) return String
   is
      CS  : SEQ_TYPE := LIST (Choice_S);
      Ch  : TREE;
      Hit : Unbounded_String;
   begin
      Is_Others := False;
      while not IS_EMPTY (CS) loop
         POP (CS, Ch);
         if KIND (Ch) = DN_CHOICE_OTHERS then
            Is_Others := True;
         elsif KIND (Ch) = DN_CHOICE_EXP then
            declare
               CV  : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Ch), Disc_Type);
               C64 : constant String := Emit_Int_Convert (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), "i64",
                 Is_Unsigned => Is_Unsigned_Scalar (Disc_Type, To_String (CV.Pir_Type)));
               Eq  : constant String := Next_Reg (Ctx.E, "vceq");
            begin
               Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & DV64 & ", " & C64);
               if Length (Hit) = 0 then
                  Hit := To_Unbounded_String (Eq);
               else
                  declare
                     O : constant String := Next_Reg (Ctx.E, "vcor");
                  begin
                     Emit_Inst (Ctx.E, O & " = or.i8 " & To_String (Hit) & ", " & Eq);
                     Hit := To_Unbounded_String (O);
                  end;
               end if;
            end;
         elsif KIND (Ch) = DN_CHOICE_RANGE then
            declare
               RT2, LoR, HiR : Unbounded_String;
               Lo64, Hi64    : Unbounded_String;
               Ge  : constant String := Next_Reg (Ctx.E, "vcge");
               Le  : constant String := Next_Reg (Ctx.E, "vcle");
               InR : constant String := Next_Reg (Ctx.E, "vcin");
               RU  : Boolean;
            begin
               Emit_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), RT2, LoR, HiR);
               RU   := Is_Unsigned_Scalar (Disc_Type, To_String (RT2));
               Lo64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (LoR), To_String (RT2), "i64", Is_Unsigned => RU));
               Hi64 := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (HiR), To_String (RT2), "i64", Is_Unsigned => RU));
               Emit_Inst (Ctx.E, Ge & " = cmp_ge_s.i64 " & DV64 & ", " & To_String (Lo64));
               Emit_Inst (Ctx.E, Le & " = cmp_le_s.i64 " & DV64 & ", " & To_String (Hi64));
               Emit_Inst (Ctx.E, InR & " = and.i8 " & Ge & ", " & Le);
               if Length (Hit) = 0 then
                  Hit := To_Unbounded_String (InR);
               else
                  declare
                     O : constant String := Next_Reg (Ctx.E, "vcor");
                  begin
                     Emit_Inst (Ctx.E, O & " = or.i8 " & To_String (Hit) & ", " & InR);
                     Hit := To_Unbounded_String (O);
                  end;
               end if;
            end;
         end if;
      end loop;
      return To_String (Hit);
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
      Src_BR : constant TREE := Subst_Base_Type (Ctx, Src_T);
      Dst_BR : constant TREE := Subst_Base_Type (Ctx, Dst_T);
      STI_R  : constant Type_Info := Get_Type_Info (Ctx, Src_BR);
      DTI_R  : constant Type_Info := Get_Type_Info (Ctx, Dst_BR);

      function Find_Comp (BR : TREE; Want : String) return TREE is
         function Search_DS (DS : TREE) return TREE is
            DL : SEQ_TYPE;
            DD : TREE;
         begin
            if Is_Void_Tree (DS) then return CONST_VOID; end if;
            DL := LIST (DS);
            while not IS_EMPTY (DL) loop
               POP (DL, DD);
               if KIND (DD) in DN_DSCRMT_DECL | DN_VARIABLE_DECL then
                  declare
                     NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                     ID : TREE;
                  begin
                     while not IS_EMPTY (NS) loop
                        POP (NS, ID);
                        if Sym_Name (ID) = Want then
                           return Canonical_Def (ID);
                        end if;
                     end loop;
                  end;
               end if;
            end loop;
            return CONST_VOID;
         end Search_DS;

         function Search_CL (CL : TREE) return TREE is
            R  : TREE;
            VP : TREE;
         begin
            if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then return CONST_VOID; end if;
            R := Search_DS (D (AS_DECL_S, CL));
            if not Is_Void_Tree (R) then return R; end if;
            VP := D (AS_VARIANT_PART, CL);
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
                        R := Search_CL (D (AS_COMP_LIST, VN));
                        if not Is_Void_Tree (R) then return R; end if;
                     end if;
                  end loop;
               end;
            end if;
            return CONST_VOID;
         end Search_CL;
         R : TREE;
      begin
         R := Search_DS (D (SM_DISCRIMINANT_S, BR));
         if not Is_Void_Tree (R) then return R; end if;
         return Search_CL (D (SM_COMP_LIST, BR));
      end Find_Comp;

      procedure Copy_Comp (Dst_CID : TREE; Is_Disc : Boolean := False) is
         Can_D   : constant TREE := Canonical_Def (Dst_CID);
         Src_CID : constant TREE := Find_Comp (Src_BR, Sym_Name (Can_D));
         DK      : constant Unsigned_32 := Tree_Key (Can_D);
         SK      : Unsigned_32;
      begin
         if Is_Void_Tree (Src_CID) or else not Ctx.Fields.Contains (DK) then return; end if;
         SK := Tree_Key (Src_CID);
         if not Ctx.Fields.Contains (SK) then return; end if;
         declare
            SFE  : constant Field_Entry := Ctx.Fields.Element (SK);
            DFE  : constant Field_Entry := Ctx.Fields.Element (DK);
            SCT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Src_CID));
            SCTI : constant Type_Info := Get_Type_Info (Ctx, SCT);
            DCT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Can_D));
            DCTI : constant Type_Info := Get_Type_Info (Ctx, DCT);
            Comp_Al : constant Natural := Natural'Max (1, Natural'Min (Max_Align, (if DFE.Has_Explicit_Offset then 1 else Natural'Max (1, DCTI.Align))));
            Desc_Al : constant Natural := Natural'Max (1, Natural'Min (Max_Align, (if DFE.Has_Explicit_Offset then 1 else 8)));
            Src_DAl : constant Natural := Natural'Max (1, Natural'Min (Max_Align, (if SFE.Has_Explicit_Offset then 1 else 8)));
         begin
            if DCTI.Kind = TK_Scalar and then SCTI.Kind = TK_Scalar then
               if Discs_Only and then not Is_Disc then
                  return;
               end if;
               declare
                  VR : Unbounded_String :=
                    To_Unbounded_String (Emit_Load_Field_Scalar (Ctx, Src_Ptr, To_String (STI_R.Pir_Type), SFE, SCT, SCTI, "rcsv", Max_Align));
               begin
                  if To_String (SCTI.Pir_Type) /= To_String (DCTI.Pir_Type) then
                     VR := To_Unbounded_String (Emit_Scalar_Coerce (Ctx, To_String (VR), To_String (SCTI.Pir_Type), To_String (DCTI.Pir_Type),
                       Is_Unsigned => Is_Unsigned_Scalar (SCT, To_String (SCTI.Pir_Type))));
                  end if;
                  Emit_Store_Field_Scalar (Ctx, Dst_Ptr, To_String (DTI_R.Pir_Type), DFE, To_String (VR), DCT, DCTI, Max_Align);
               end;
            else
               declare
                  SP : constant String := Emit_Field_Addr (Ctx, Src_Ptr, To_String (STI_R.Pir_Type), SFE, "rcsp");
                  DP : constant String := Emit_Field_Addr (Ctx, Dst_Ptr, To_String (DTI_R.Pir_Type), DFE, "rcdp");
               begin
                  if SCTI.Kind = TK_Record and then DCTI.Kind = TK_Record
                    and then (Discs_Only or else Needs_Record_Rep_Conv (Ctx, SCT, DCT))
                  then
                     Emit_Record_Rep_Copy_Into (Ctx, DP, DCT, SP, SCT, Discs_Only => Discs_Only, Max_Align => Comp_Al);
                  elsif DCTI.Kind = TK_Constrained_Array and then DCTI.Is_Dynamic then
                     -- Deep-copy dynamic constrained array descriptor (or allocate fresh buffer on Discs_Only OUT entry!)
                     declare
                        SV : Expr_Val;
                     begin
                        Emit_Unpack_Arr_Desc (Ctx, SP, SCT, SV, Align => Src_DAl);
                        declare
                           ETI_D : constant Type_Info := Get_Type_Info (Ctx, DCTI.Elem_Type);
                           EAl_D : constant Natural := Elem_Storage_Align (ETI_D);
                           ESz_D : constant Natural := Elem_Storage_Size (ETI_D);
                           ND_D  : constant Natural := Natural'Max (1, Natural'Min (DCTI.NDims, Max_Array_Dims));
                           T_D, B_D : Unbounded_String;
                           NP_D     : Unbounded_String;
                        begin
                           Emit_Array_Byte_Size_I64 (Ctx, SV.First_Regs, SV.Last_Regs, ND_D, ESz_D, T_D, B_D, Is_Bit_Packed => DCTI.Is_Bit_Packed);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (B_D), EAl_D, "rc"), "ptr", NP_D);
                           if not Discs_Only then
                              Emit_Copy_Composite (Ctx, To_String (NP_D), SV, DCT);
                           end if;
                           Emit_Store_Arr_Desc (Ctx, DP, To_String (NP_D), SV.First_Regs, SV.Last_Regs, ND_D, Align => Desc_Al);
                        end;
                     end;
                  elsif Discs_Only and then DCTI.Kind = TK_Constrained_Array and then not DCTI.Is_Dynamic then
                     -- P6-W5.10: Recursively copy discriminants & allocate dynamic array descriptors inside nested static arrays!
                     declare
                        procedure Copy_Static_Arr_Discs
                          (D_Arr_Ptr, S_Arr_Ptr : String;
                           D_Arr_T, S_Arr_T     : TREE;
                           Arr_Al               : Natural)
                        is
                           SATI : constant Type_Info := Get_Type_Info (Ctx, S_Arr_T);
                           DATI : constant Type_Info := Get_Type_Info (Ctx, D_Arr_T);
                           SETI : constant Type_Info := Get_Type_Info (Ctx, SATI.Elem_Type);
                           DETI : constant Type_Info := Get_Type_Info (Ctx, DATI.Elem_Type);
                           Tot  : Integer_64;
                           Ovf  : Boolean;
                        begin
                           Static_Array_Total_Elems (DATI, Tot, Ovf);
                           if Ovf or else Tot <= 0 then
                              return;
                           end if;
                           if DETI.Kind /= TK_Record
                             and then not Type_Has_Dyn_Arr (Ctx, DATI.Elem_Type)
                             and then not (DETI.Kind = TK_Constrained_Array and then not DETI.Is_Dynamic)
                           then
                              return;
                           end if;
                           declare
                              SE_Sz : constant Natural := Elem_Storage_Size (SETI);
                              DE_Sz : constant Natural := Elem_Storage_Size (DETI);
                              L_H   : constant String := Next_Label (Ctx.E, "rcah");
                              L_B   : constant String := Next_Label (Ctx.E, "rcab");
                              L_E   : constant String := Next_Label (Ctx.E, "rcae");
                              IR    : constant String := Next_Reg (Ctx.E, "rcai");
                              Cnd   : constant String := Next_Reg (Ctx.E, "rcac");
                           begin
                              Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
                              Emit_Label (Ctx.E, L_H, IR & ": i64");
                              Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & Img (Long_Long_Integer (Tot)));
                              Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_E);
                              Emit_Label (Ctx.E, L_B);
                              declare
                                 S_Off : constant String := Next_Reg (Ctx.E, "rcso");
                                 D_Off : constant String := Next_Reg (Ctx.E, "rcdo");
                                 S_EP  : constant String := Next_Reg (Ctx.E, "rcse");
                                 D_EP  : constant String := Next_Reg (Ctx.E, "rcde");
                                 Nxt   : constant String := Next_Reg (Ctx.E, "rcan");
                              begin
                                 Emit_Inst (Ctx.E, S_Off & " = mul.i64 " & IR & ", " & Img (SE_Sz));
                                 Emit_Inst (Ctx.E, D_Off & " = mul.i64 " & IR & ", " & Img (DE_Sz));
                                 Emit_Inst (Ctx.E, S_EP & " = ptr_add.i64 " & S_Arr_Ptr & ", " & S_Off & " [inbounds]");
                                 Emit_Inst (Ctx.E, D_EP & " = ptr_add.i64 " & D_Arr_Ptr & ", " & D_Off & " [inbounds]");
                                 if DETI.Kind = TK_Record and then SETI.Kind = TK_Record then
                                    Emit_Record_Rep_Copy_Into (Ctx, D_EP, DATI.Elem_Type, S_EP, SATI.Elem_Type, Discs_Only => True, Max_Align => Arr_Al);
                                 elsif DETI.Kind = TK_Constrained_Array and then DETI.Is_Dynamic then
                                    declare
                                       SV2 : Expr_Val;
                                       ET2 : constant Type_Info := Get_Type_Info (Ctx, DETI.Elem_Type);
                                       T2, B2, NP2 : Unbounded_String;
                                       ND2 : constant Natural := Natural'Max (1, Natural'Min (DETI.NDims, Max_Array_Dims));
                                    begin
                                       Emit_Unpack_Arr_Desc (Ctx, S_EP, SATI.Elem_Type, SV2, Align => Src_DAl);
                                       Emit_Array_Byte_Size_I64 (Ctx, SV2.First_Regs, SV2.Last_Regs, ND2, Elem_Storage_Size (ET2), T2, B2, Is_Bit_Packed => DETI.Is_Bit_Packed);
                                       Emit_Call_Or_Invoke (Ctx, "@__ada_alloc",
                                         Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (B2), Elem_Storage_Align (ET2), "rc2"), "ptr", NP2);
                                       Emit_Store_Arr_Desc (Ctx, D_EP, To_String (NP2), SV2.First_Regs, SV2.Last_Regs, ND2, Align => Desc_Al);
                                    end;
                                 elsif DETI.Kind = TK_Constrained_Array and then not DETI.Is_Dynamic
                                   and then SETI.Kind = TK_Constrained_Array and then not SETI.Is_Dynamic
                                 then
                                    Copy_Static_Arr_Discs (D_EP, S_EP, DATI.Elem_Type, SATI.Elem_Type, Arr_Al);
                                 end if;
                                 Emit_Inst (Ctx.E, Nxt & " = add.i64 " & IR & ", 1 [unsafe_s]");
                                 Emit_Term (Ctx.E, "jmp " & L_H & "(" & Nxt & ")");
                              end;
                              Emit_Label (Ctx.E, L_E);
                           end;
                        end Copy_Static_Arr_Discs;
                     begin
                        Copy_Static_Arr_Discs (DP, SP, DCT, SCT, Comp_Al);
                     end;
                  elsif not Discs_Only then
                     declare
                        SV : Expr_Val;
                     begin
                        SV.Kind := EK_Addr; SV.Reg := To_Unbounded_String (SP);
                        SV.Pir_Type := SCTI.Pir_Type; SV.Ada_Type := SCT; SV.Align := 1;
                        Emit_Copy_Composite (Ctx, DP, SV, DCT, Max_Align => Comp_Al);
                     end;
                  end if;
               end;
            end if;
         end;
      end Copy_Comp;

      procedure Copy_DS (DS : TREE; Is_Disc : Boolean := False) is
         DL : SEQ_TYPE;
         DD : TREE;
      begin
         if Is_Void_Tree (DS) then return; end if;
         DL := LIST (DS);
         while not IS_EMPTY (DL) loop
            POP (DL, DD);
            if KIND (DD) in DN_DSCRMT_DECL | DN_VARIABLE_DECL then
               declare
                  NS : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                  ID : TREE;
               begin
                  while not IS_EMPTY (NS) loop
                     POP (NS, ID);
                     Copy_Comp (ID, Is_Disc => Is_Disc);
                  end loop;
               end;
            end if;
         end loop;
      end Copy_DS;

      procedure Copy_CL (CL : TREE) is
         VP : TREE;
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then return; end if;
         Copy_DS (D (AS_DECL_S, CL));
         VP := D (AS_VARIANT_PART, CL);
         if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
           and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
         then
            -- Dispatch ONLY the active variant matching the source discriminant!
            declare
               D_Name  : constant TREE := D (AS_NAME, VP);
               D_Def   : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D_Name)));
               Src_D   : constant TREE := Find_Comp (Src_BR, Sym_Name (D_Def));
               SD_K    : constant Unsigned_32 := (if not Is_Void_Tree (Src_D) then Tree_Key (Src_D) else 0);
            begin
               if SD_K /= 0 and then Ctx.Fields.Contains (SD_K) then
                  declare
                     SFE    : constant Field_Entry := Ctx.Fields.Element (SD_K);
                     DT_A   : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Src_D));
                     DTI    : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                     DV64   : constant String := Emit_Load_Field_I64 (Ctx, Src_Ptr, To_String (STI_R.Pir_Type), SFE, DT_A, DTI, Max_Align => Max_Align);
                     VL     : SEQ_TYPE := LIST (D (AS_VARIANT_S, VP));
                     VN     : TREE;
                     L_VEnd : constant String := Next_Label (Ctx.E, "rcve");
                  begin
                     while not IS_EMPTY (VL) loop
                        POP (VL, VN);
                        if KIND (VN) = DN_VARIANT then
                           declare
                              Has_Others : Boolean := False;
                              Hit        : constant String :=
                                Emit_Variant_Choice_Match (Ctx, DV64, DT_A, D (AS_CHOICE_S, VN), Has_Others);
                              L_Hit      : constant String := Next_Label (Ctx.E, "rcvh");
                              L_Nxt      : constant String := Next_Label (Ctx.E, "rcvn");
                           begin
                              if Has_Others then
                                 Copy_CL (D (AS_COMP_LIST, VN));
                                 Emit_Term (Ctx.E, "jmp " & L_VEnd);
                                 Emit_Label (Ctx.E, L_Nxt);
                              elsif Hit'Length > 0 then
                                 Emit_Term (Ctx.E, "br " & Hit & ", " & L_Hit & ", " & L_Nxt);
                                 Emit_Label (Ctx.E, L_Hit);
                                 Copy_CL (D (AS_COMP_LIST, VN));
                                 Emit_Term (Ctx.E, "jmp " & L_VEnd);
                                 Emit_Label (Ctx.E, L_Nxt);
                              end if;
                           end;
                        end if;
                     end loop;
                     Emit_Term (Ctx.E, "jmp " & L_VEnd);
                     Emit_Label (Ctx.E, L_VEnd);
                  end;
               end if;
            end;
         end if;
      end Copy_CL;
   begin
      if Is_Void_Tree (Src_BR) or else Is_Void_Tree (Dst_BR)
        or else KIND (Src_BR) /= DN_RECORD or else KIND (Dst_BR) /= DN_RECORD
      then
         return;
      end if;
      if DTI_R.Byte_Size > 0 then
         Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI_R.Byte_Size) & ", align " & Img (Natural'Max (1, Natural'Min (Natural'Max (1, DTI_R.Align), Max_Align))));
      end if;
      Copy_DS (D (SM_DISCRIMINANT_S, Dst_BR), Is_Disc => True);
      Copy_CL (D (SM_COMP_LIST, Dst_BR));
   end Emit_Record_Rep_Copy_Into;

   procedure Emit_Default_Init
     (Ctx            : in out Context;
      Dst_Ptr        : String;
      Dst_Type       : TREE;
      Activate_Tasks : Boolean := False;
      Max_Align      : Natural := 8)
   is
      RT  : constant TREE := Subst_Resolve_Type (Ctx, Dst_Type);
      BT  : constant TREE := Subst_Base_Type (Ctx, RT);
      DTI : constant Type_Info := Get_Type_Info (Ctx, RT);
      Ptr_Al : constant Natural := Natural'Max (1, Natural'Min (8, Max_Align));
   begin
      if Is_Void_Tree (RT) then
         return;
      end if;
      if Is_Task_Type (RT) then
         declare
            TH : constant String := Emit_Create_Task_Handle (Ctx, RT, Activate_Now => Activate_Tasks);
         begin
            Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & Dst_Ptr & ", align " & Img (Ptr_Al));
         end;
         return;
      elsif Is_Access_Type (RT) then
         Emit_Inst (Ctx.E, "store.ptr 0, " & Dst_Ptr & ", align " & Img (Ptr_Al));
         return;
      elsif DTI.Kind = TK_Record and then not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
         -- Zero record storage so unused variant-union padding bytes are deterministic (e.g. c37215f)
         if DTI.Byte_Size > 0 then
            Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI.Byte_Size) & ", align " & Img (Natural'Max (1, Natural'Min (Natural'Max (1, DTI.Align), Max_Align))));
         end if;
         -- 1. Discriminants (constrained values take precedence over default values)
         declare
            FIdx : Natural := 0;
            DS   : constant TREE := D (SM_DISCRIMINANT_S, BT);
            ND   : constant TREE := (if KIND (RT) = DN_CONSTRAINED_RECORD then D (SM_NORMALIZED_DSCRMT_S, RT) else CONST_VOID);
            NDL         : SEQ_TYPE := (if Is_Void_Tree (ND) then MAKE else LIST (ND));
            Bound_Discs : Temp_Var_Scope;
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
                           NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                           DID : TREE;
                           Def_E : constant TREE := D (AS_EXP, DD);
                        begin
                           while not IS_EMPTY (NS) loop
                              POP (NS, DID);
                              declare
                                 CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DID));
                                 CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                                 Init_E : TREE := D (SM_INIT_EXP, DID);
                                 FP  : constant String := Next_Reg (Ctx.E, "dfp");
                                 DK  : constant Unsigned_32 := Tree_Key (Canonical_Def (DID));
                                 DVInfo : Var_Info;
                              begin
                                 if Is_Void_Tree (Init_E) then
                                    Init_E := Def_E;
                                 end if;
                                 if not IS_EMPTY (NDL) then
                                    POP (NDL, Init_E);
                                 end if;
                                 -- P3-6.3 & P3-6.4: Honor record rep clauses & bitfields for discriminants in Emit_Default_Init!
                                 declare
                                    Has_DFE : constant Boolean := Ctx.Fields.Contains (DK);
                                    DFE     : constant Field_Entry := (if Has_DFE then Ctx.Fields.Element (DK) else (others => <>));
                                    Is_BF_D : constant Boolean := Has_DFE and then Uses_Bitfield_Access (Ctx, DFE, CT);
                                 begin
                                    if not Is_BF_D then
                                       if Has_DFE and then (DFE.In_Union or else DFE.Has_Explicit_Offset) then
                                          declare
                                             Off_R : constant String := Next_Reg (Ctx.E, "ddo");
                                          begin
                                             Emit_Inst (Ctx.E, Off_R & " = const.i64 " & Img (DFE.Byte_Offset));
                                             Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & Dst_Ptr & ", " & Off_R & " [inbounds]");
                                          end;
                                       else
                                          Emit_Inst (Ctx.E,
                                            FP & " = field_ptr " & To_String (DTI.Pir_Type) & ", " &
                                            Dst_Ptr & ", " & Img (FIdx));
                                       end if;
                                    end if;
                                    if not Is_Void_Tree (Init_E) then
                                       declare
                                          VR : Unbounded_String;
                                       begin
                                          declare
                                             SD_I64 : Unbounded_String;
                                          begin
                                          if KIND (RT) = DN_CONSTRAINED_RECORD
                                            and then Try_Load_Saved_Disc_I64 (Ctx, RT, FIdx + 1, CT, SD_I64)
                                          then
                                             VR := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (SD_I64), "i64", To_String (CTI.Pir_Type)));
                                          else
                                             declare
                                                DV : constant Expr_Val := Emit_Expr (Ctx, Init_E, CT);
                                             begin
                                                VR := To_Unbounded_String
                                                  (Emit_Typed_Scalar_Convert
                                                     (Ctx, To_String (DV.Reg), DV.Ada_Type, To_String (DV.Pir_Type),
                                                      CT, To_String (CTI.Pir_Type), Check_Range => True));
                                             end;
                                          end if;
                                          end;
                                          if Is_BF_D then
                                             Emit_Bitfield_Store (Ctx, Dst_Ptr, DFE, To_String (VR), To_String (CTI.Pir_Type), CT);
                                          else
                                             declare
                                                MVR : constant String := Emit_Mem_Encode_Scalar (Ctx, To_String (VR), To_String (CTI.Pir_Type), CT);
                                             begin
                                                Emit_Inst (Ctx.E,
                                                  "store." & To_String (CTI.Pir_Type) & " " & MVR &
                                                  ", " & FP & ", align " & Img (Natural'Max (1, Natural'Min (Max_Align, (if Has_DFE then Explicit_Field_Align (DFE, CTI.Align) else CTI.Align)))));
                                             end;
                                          end if;
                                       end;
                                    end if;
                                    -- Temporarily bind discriminant in Ctx.Vars so component default
                                    -- expressions referencing this discriminant read from FP / bitfield!
                                    DVInfo.Kind       := VK_Local_Alloca;
                                    DVInfo.Pir_Type   := CTI.Pir_Type;
                                    DVInfo.Ada_Type   := CT;
                                    DVInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                                    if Is_BF_D then
                                       DVInfo.Pir_Name    := To_Unbounded_String (Dst_Ptr);
                                       DVInfo.Is_Bitfield := True;
                                       DVInfo.BF_FE       := DFE;
                                       DVInfo.Align       := 1;
                                    else
                                       DVInfo.Pir_Name := To_Unbounded_String (FP);
                                       DVInfo.Align    := (if Has_DFE then Explicit_Field_Align (DFE, CTI.Align) else CTI.Align);
                                    end if;
                                    Bind_Temp_Var (Ctx, Bound_Discs, DK, DVInfo);
                                 end;
                              end;
                              FIdx := FIdx + 1;
                           end loop;
                        end;
                     end if;
                  end loop;
               end;
            end if;

            -- 2. Fixed & variant record components via unified Emit_Init_Rec_Comp (P6-W5.4 / W5.7 / dedupe)
            declare
               CL : constant TREE := D (SM_COMP_LIST, BT);

               procedure Emit_Init_Rec_Comp
                 (CID          : TREE;
                  IE           : TREE;
                  Fallback_Idx : Integer)
               is
                  CID_K       : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
                  CT          : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                  CTI         : constant Type_Info := Get_Type_Info (Ctx, CT);
                  Has_FE      : constant Boolean := Ctx.Fields.Contains (CID_K);
                  FE          : constant Field_Entry := (if Has_FE then Ctx.Fields.Element (CID_K) else (others => <>));
                  Ov          : Comp_Saved_Overlay;
                  FP          : Unbounded_String;
                  Comp_Al     : constant Natural :=
                    Natural'Max (1, Natural'Min (Max_Align, (if Has_FE and then FE.Has_Explicit_Offset then 1 else Natural'Max (1, CTI.Align))));
                  Desc_Al     : constant Natural :=
                    Natural'Max (1, Natural'Min (Max_Align, (if Has_FE and then FE.Has_Explicit_Offset then 1 else 8)));
               begin
                  if not Has_FE and then Fallback_Idx < 0 then
                     return;
                  end if;
                  Push_Comp_Saved_Overlay (Ctx, CID_K, CT, CTI, Ov);

                  if Has_FE then
                     FP := To_Unbounded_String (Emit_Field_Addr (Ctx, Dst_Ptr, To_String (DTI.Pir_Type), FE, "cfp"));
                  else
                     declare
                        FP_R : constant String := Next_Reg (Ctx.E, "cfp");
                     begin
                        Emit_Inst (Ctx.E, FP_R & " = field_ptr " & To_String (DTI.Pir_Type) & ", " & Dst_Ptr & ", " & Img (Fallback_Idx));
                        FP := To_Unbounded_String (FP_R);
                     end;
                  end if;

                  -- LRM 3.7.2(5) / 3.8(4) (03_7-04): Check discriminant-dependent constrained access
                  -- component subtype even when default-initialized to null, without re-evaluating non-discriminant exprs (c37003a).
                  declare
                     CT_R : constant TREE := Subst_Resolve_Type (Ctx, CT);
                     DT_C : constant TREE :=
                       (if not Is_Void_Tree (CT_R) and then KIND (CT_R) = DN_CONSTRAINED_ACCESS
                        then Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, CT_R)) else CONST_VOID);
                     Rec_BT_D : constant TREE := Subst_Base_Type (Ctx, Dst_Type);
                  begin
                     if not Is_Void_Tree (DT_C)
                       and then not Ctx.Saved_Type_Discs.Contains (Tree_Key (DT_C))
                       and then not Ctx.Saved_Type_Ranges.Contains (Tree_Key (DT_C))
                       and then not Is_Void_Tree (Rec_BT_D) and then KIND (Rec_BT_D) = DN_RECORD
                       and then not Is_Void_Tree (D (SM_DISCRIMINANT_S, Rec_BT_D))
                       and then not IS_EMPTY (LIST (D (SM_DISCRIMINANT_S, Rec_BT_D)))
                     then
                        Emit_Type_Elab_Checks (Ctx, CT, Save_Allowed => False);
                     end if;
                  end;
                  if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic and then Is_Void_Tree (IE) then
                     declare
                        ETI           : constant Type_Info := Get_Type_Info (Ctx, CTI.Elem_Type);
                        Firsts, Lasts : Str_Array_4;
                        Tot64, DataP  : Unbounded_String;
                     begin
                        Emit_Alloc_And_Store_Dyn_Arr_Desc (Ctx, To_String (FP), CT, CTI, Firsts, Lasts, Tot64, DataP, Desc_Al => Desc_Al);
                        if Elem_Needs_Default_Init (Ctx, CTI.Elem_Type, ETI) then
                           Emit_Default_Init_Array_Loop (Ctx, To_String (DataP), To_String (Tot64), CTI.Elem_Type, ETI,
                             Activate_Tasks => Activate_Tasks);
                        end if;
                     end;
                  elsif not Is_Void_Tree (IE) then
                     if CTI.Kind = TK_Scalar then
                        declare
                           V  : constant Expr_Val := Emit_Expr (Ctx, IE, CT);
                           DP : constant String := To_String (CTI.Pir_Type);
                           VR : constant String :=
                             Emit_Typed_Scalar_Convert
                               (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                                CT, DP, Check_Range => True);
                        begin
                           Emit_Discriminant_Check (Ctx, VR, CT, Is_Access => True);
                           if Has_FE and then Uses_Bitfield_Access (Ctx, FE, CT) then
                              Emit_Bitfield_Store (Ctx, Dst_Ptr, FE, VR, DP, CT);
                           else
                              declare
                                 MVR : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, DP, CT);
                              begin
                                 Emit_Inst (Ctx.E,
                                   "store." & DP & " " & MVR & ", " & To_String (FP) & ", align " &
                                   Img (Natural'Max (1, Natural'Min (Max_Align, (if Has_FE then Explicit_Field_Align (FE, CTI.Align) else CTI.Align)))));
                              end;
                           end if;
                        end;
                     else
                        Emit_Init_Nested_Comp (Ctx, To_String (FP), CT, CTI, IE, Comp_Al => Comp_Al, Desc_Al => Desc_Al);
                     end if;
                  elsif Elem_Needs_Default_Init (Ctx, CT, CTI) then
                     Emit_Default_Init (Ctx, To_String (FP), CT, Activate_Tasks => Activate_Tasks, Max_Align => Comp_Al);
                  end if;

                  Pop_Comp_Saved_Overlay (Ctx, Ov);
               end Emit_Init_Rec_Comp;

               procedure Emit_Variant_Part_Default_Init (VP : TREE) is
               begin
                  if Is_Void_Tree (VP) or else KIND (VP) /= DN_VARIANT_PART then
                     return;
                  end if;
                  declare
                     DDef : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
                     DK   : Unsigned_32 := Tree_Key (DDef);
                  begin
                     if not Ctx.Vars.Contains (DK) then
                        DK := Lookup_Record_Field_Key (Ctx, Dst_Type, DDef);
                     end if;
                     if Ctx.Vars.Contains (DK) then
                        declare
                           DV  : constant Var_Info := Ctx.Vars.Element (DK);
                           D64 : Unbounded_String;
                           procedure Handle_Var (C : in out Context; VCL : TREE) is
                           begin
                              if not Is_Void_Tree (VCL) then
                                 if not Is_Void_Tree (D (AS_DECL_S, VCL)) then
                                    declare
                                       VDL   : SEQ_TYPE := LIST (D (AS_DECL_S, VCL));
                                       VDecl : TREE;
                                    begin
                                       while not IS_EMPTY (VDL) loop
                                          POP (VDL, VDecl);
                                          if KIND (VDecl) = DN_VARIABLE_DECL then
                                             declare
                                                VNS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, VDecl));
                                                VCID : TREE;
                                             begin
                                                while not IS_EMPTY (VNS) loop
                                                   POP (VNS, VCID);
                                                   Emit_Init_Rec_Comp (VCID, D (AS_EXP, VDecl), Fallback_Idx => -1);
                                                end loop;
                                             end;
                                          end if;
                                       end loop;
                                    end;
                                 end if;
                                 if not Is_Void_Tree (D (AS_VARIANT_PART, VCL)) then
                                    Emit_Variant_Part_Default_Init (D (AS_VARIANT_PART, VCL));
                                 end if;
                              end if;
                           end Handle_Var;
                           procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                        begin
                           if DV.Is_Bitfield then
                              declare
                                 BV : constant String := Emit_Bitfield_Load (Ctx, To_String (DV.Pir_Name), DV.BF_FE, DV.Ada_Type);
                              begin
                                 D64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, BV, To_String (DV.Pir_Type), DV.Ada_Type));
                              end;
                           else
                              declare
                                 DVal : constant String := Next_Reg (Ctx.E, "vdv");
                                 DDec : Unbounded_String;
                              begin
                                 Emit_Inst (Ctx.E, DVal & " = load." & To_String (DV.Pir_Type) & " " & To_String (DV.Pir_Name) & ", align " & Img (Natural'Max (1, Natural'Min (Max_Align, DV.Align))));
                                 DDec := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, DVal, To_String (DV.Pir_Type), DV.Ada_Type));
                                 D64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (DDec), To_String (DV.Pir_Type), DV.Ada_Type));
                              end;
                           end if;
                           Dispatch_V (Ctx, VP, To_String (D64), DV.Ada_Type, "vdi");
                        end;
                     end if;
                  end;
               end Emit_Variant_Part_Default_Init;
            begin
               if not Is_Void_Tree (CL) and then not Is_Void_Tree (D (AS_DECL_S, CL)) then
                  declare
                     DL   : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
                     Decl : TREE;
                  begin
                     while not IS_EMPTY (DL) loop
                        POP (DL, Decl);
                        if KIND (Decl) = DN_VARIABLE_DECL then
                           declare
                              NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, Decl));
                              CID : TREE;
                           begin
                              while not IS_EMPTY (NS) loop
                                 POP (NS, CID);
                                 Emit_Init_Rec_Comp (CID, D (AS_EXP, Decl), Fallback_Idx => FIdx);
                                 FIdx := FIdx + 1;
                              end loop;
                           end;
                        end if;
                     end loop;
                  end;
               end if;
               if not Is_Void_Tree (CL) and then not Is_Void_Tree (D (AS_VARIANT_PART, CL)) then
                  Emit_Variant_Part_Default_Init (D (AS_VARIANT_PART, CL));
               end if;
            end;

            -- Clean up temporary discriminant bindings (restoring any outer bindings!)
            Restore_Temp_Vars (Ctx, Bound_Discs);
         end;

      elsif DTI.Kind = TK_Constrained_Array and then DTI.Is_Dynamic then
         -- Embedded @__ada_arr_desc for a dynamically-constrained array element (c32001b, c42007g, c43205k, c43214f, cd2a81a)
         declare
            ETI : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
            Firsts, Lasts : Str_Array_4;
            Tot64, DataP  : Unbounded_String;
         begin
            Emit_Alloc_And_Store_Dyn_Arr_Desc (Ctx, Dst_Ptr, Dst_Type, DTI, Firsts, Lasts, Tot64, DataP,
              Desc_Al => Natural'Min (8, Max_Align), Check_Base_Bounds => False);
            if Elem_Needs_Default_Init (Ctx, DTI.Elem_Type, ETI) then
               Emit_Default_Init_Array_Loop (Ctx, To_String (DataP), To_String (Tot64), DTI.Elem_Type, ETI,
                 Activate_Tasks => Activate_Tasks);
            end if;
         end;

      elsif DTI.Kind = TK_Constrained_Array and then not DTI.Is_Dynamic then
         -- Only emit default init loop for arrays whose elements need default init (access / record / nested array)
         declare
            ETI : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
         begin
            if Elem_Needs_Default_Init (Ctx, DTI.Elem_Type, ETI) then
               declare
                  N_Tot : Integer_64;
                  Ovf   : Boolean;
               begin
                  Static_Array_Total_Elems (DTI, N_Tot, Ovf);
                  if not Ovf and then N_Tot > 0 then
                     Emit_Default_Init_Array_Loop (Ctx, Dst_Ptr, Img (Long_Long_Integer (N_Tot)), DTI.Elem_Type, ETI,
                       Activate_Tasks => Activate_Tasks,
                       Max_Align      => Natural'Max (1, Natural'Min (Max_Align, Natural'Max (1, ETI.Align))));
                  end if;
               end;
            elsif DTI.Byte_Size > 0 and then DTI.Byte_Size <= 65_536 then
               -- Zero uninitialized local scalar/enum arrays (e.g. String in cc3126a) so
               -- reading an uninitialized Character element cannot hit stack garbage > 127.
               Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI.Byte_Size) & ", align " & Img (Natural'Max (1, Natural'Min (Natural'Max (1, DTI.Align), Max_Align))));
            end if;
         end;
      end if;
   end Emit_Default_Init;

end Cg_Expr.Composite;
