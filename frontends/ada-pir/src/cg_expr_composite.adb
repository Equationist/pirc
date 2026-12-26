-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with A83_Vectors;
with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Arrays;
with Cg_Expr_Scalar;

package body Cg_Expr_Composite is

   -- Scoped overlay for Saved_Type_Discs / Saved_Type_Ranges keyed by component CID_K (reuses Var_Saved_Overlay)
   procedure Push_Comp_Saved_Overlay
     (Ctx   : Context;
      CID_K : Unsigned_32;
      CT    : TREE;
      CTI   : Type_Info;
      Ov    : out Var_Saved_Overlay)
   is
      RT_C   : constant TREE := Subst_Resolve_Type (Ctx, CT);
      Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
      CK_T   : constant Unsigned_32 := Inst_Tagged_Key (CID_K, Tag);
      Loc_Ov : Var_Saved_Overlay;

      procedure Push_SR (K : Unsigned_32; SR : Saved_Range_Info) is
      begin
         if Loc_Ov.Rng_Count < Max_Array_Dims then
            Loc_Ov.Rng_Count := Loc_Ov.Rng_Count + 1;
            Loc_Ov.Rngs (Loc_Ov.Rng_Count).Key := K;
            if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, K) then
               Loc_Ov.Rngs (Loc_Ov.Rng_Count).Had_Orig := True;
               Loc_Ov.Rngs (Loc_Ov.Rng_Count).Orig     := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, K);
            end if;
            Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, K, SR);
         end if;
      end Push_SR;
   begin
      Ov := Loc_Ov;
      if Is_Void_Tree (RT_C) then
         return;
      end if;
      Loc_Ov.Has_Comp_Key  := True;
      Loc_Ov.Prev_Comp_Key := Ctx.Cur_Comp_Key;
      Ctx.Cur_Comp_Key     := CID_K;
      if Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, CK_T) then
         Loc_Ov.Disc_Key := Inst_Tagged_Key (Tree_Key (RT_C), Tag);
         if Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, Loc_Ov.Disc_Key) then
            Loc_Ov.Had_Disc  := True;
            Loc_Ov.Orig_Disc := Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, Loc_Ov.Disc_Key);
         end if;
         Saved_Disc_Maps.Include (Ctx.Saved_Type_Discs, Loc_Ov.Disc_Key, Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, CK_T));
      elsif KIND (RT_C) = DN_CONSTRAINED_ARRAY then
         for D_I in 1 .. Min_Nat (CTI.NDims, Max_Array_Dims) loop
            if not Is_Void_Tree (CTI.Dims (D_I).Idx_Type) then
               declare
                  DK : constant Unsigned_32 := Inst_Tagged_Key (CID_K, Tag & "_cd" & Img (D_I));
                  IK : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (Subst_Resolve_Type (Ctx, CTI.Dims (D_I).Idx_Type)), Tag);
               begin
                  if Saved_Range_Maps.Contains (Ctx.Saved_Var_Acc_Ranges, DK) then
                     Push_SR (IK, Saved_Range_Maps.Element (Ctx.Saved_Var_Acc_Ranges, DK));
                  elsif D_I = 1 and then Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, CK_T) then
                     Push_SR (IK, Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, CK_T));
                  end if;
               end;
            end if;
         end loop;
      elsif Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, CK_T) then
         Push_SR (Inst_Tagged_Key (Tree_Key (RT_C), Tag), Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, CK_T));
      end if;
      Ov := Loc_Ov;
   end Push_Comp_Saved_Overlay;

   procedure Emit_Alloc_And_Store_Dyn_Arr_Desc
     (Ctx               : Context;
      Desc_Ptr          : String;
      Arr_T             : TREE;
      ATI               : Type_Info;
      Firsts            : out Str_Array_4;
      Lasts             : out Str_Array_4;
      Tot64             : out Unbounded_String;
      DataP             : out Unbounded_String;
      Desc_Al           : Natural := 8;
      Check_Base_Bounds : Boolean := True;
      Allow_Stack_Alloc : Boolean := False);

   -- Shared initializer for a nested composite component/element (dynamic constrained array,
   -- static constrained array with exact/named bounds, or record with discriminant check).
   procedure Emit_Init_Nested_Comp
     (Ctx               : Context;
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
            ND_A          : constant Natural := Max_Nat (1, Min_Nat (CTI.NDims, Max_Array_Dims));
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
                  Eval_T : TREE := Comp_T;
                  SV     : Expr_Val;
                  Tgt    : Expr_Val;
               begin
                  if Is_Par then
                     Eval_T := Subst_Base_Type (Ctx, Comp_T);
                  end if;
                  SV := Emit_Expr (Ctx, Val_Node, Eval_T);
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
              and then (KIND (Val_Node) /= DN_AGGREGATE and then KIND (Val_Node) /= DN_STRING_LITERAL);
         begin
            if CTI.Kind = TK_Constrained_Array
              and then not Is_Void_Tree (Val_Node) and then KIND (Val_Node) = DN_AGGREGATE
              and then Is_Named_No_Others_Agg (Val_Node, Max_Nat (1, Min_Nat (CTI.NDims, Max_Array_Dims)))
            then
               declare
                  SV : constant Expr_Val := Emit_Expr (Ctx, Val_Node, Comp_T);
               begin
                  Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Comp_T, CTI, SV, Exact_Bounds => True);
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

   -- P6-W5.3 / W5.6 / W5.11: Shared static discrete range resolver (DN_RANGE, DN_DISCRETE_SUBTYPE, DN_RANGE_ATTRIBUTE)
   procedure Try_Get_Static_Discrete_Range
     (Ctx   : Context;
      DR    : TREE;
      Lo    : out Integer_64;
      Hi    : out Integer_64;
      Found : out Boolean)
   is
      K : NODE_NAME;
   begin
      Lo    := 0;
      Hi    := 0;
      Found := False;
      if Is_Void_Tree (DR) then
         return;
      end if;
      K := KIND (DR);
      if K = DN_RANGE then
         declare
            V1 : constant TREE := Safe_SM_Value (D (AS_EXP1, DR));
            V2 : constant TREE := Safe_SM_Value (D (AS_EXP2, DR));
         begin
            if Has_Static_Val (V1) and then Has_Static_Val (V2) then
               Lo    := Eval_Int64 (V1);
               Hi    := Eval_Int64 (V2);
               Found := True;
               return;
            end if;
         end;
      elsif K = DN_DISCRETE_SUBTYPE then
         declare
            Sub_N : constant TREE := D (AS_SUBTYPE_INDICATION, DR);
            Con_N : TREE := CONST_VOID;
            TM    : TREE := CONST_VOID;
            St    : Boolean := False;
         begin
            if not Is_Void_Tree (Sub_N) then
               if KIND (Sub_N) = DN_SUBTYPE_INDICATION then
                  Con_N := D (AS_CONSTRAINT, Sub_N);
                  TM    := Get_Name_Defn (D (AS_NAME, Sub_N));
               else
                  TM    := Get_Name_Defn (Sub_N);
               end if;
            end if;
            if not Is_Void_Tree (Con_N) then
               Try_Get_Static_Discrete_Range (Ctx, Con_N, Lo, Hi, Found);
               return;
            end if;
            if not Is_Void_Tree (TM) and then KIND (TM) in CLASS_TYPE_NAME then
               Get_Discrete_Bounds (Subst_Tree (Ctx, D (SM_TYPE_SPEC, TM)), St, Lo, Hi);
               Found := St;
               return;
            end if;
         end;
      elsif K = DN_RANGE_ATTRIBUTE then
         declare
            Pfx     : constant TREE := D (AS_NAME, DR);
            Dim     : Natural := 1;
            Exp     : constant TREE := D (AS_EXP, DR);
            Pfx_Def : TREE := CONST_VOID;
            TS      : TREE := CONST_VOID;
         begin
            if not Is_Void_Tree (Pfx) and then (KIND (Pfx) = DN_USED_NAME_ID or else KIND (Pfx) = DN_SELECTED or else KIND (Pfx) = DN_USED_OBJECT_ID) then
               Pfx_Def := Get_Name_Defn (Pfx);
            end if;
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
                     Lo    := TI.Dims (Dim).First;
                     Hi    := TI.Dims (Dim).Last;
                     Found := True;
                     return;
                  end if;
               end;
            end if;
         end;
      end if;
   end Try_Get_Static_Discrete_Range;

   -- P6-W5.8: Single canonical check for embedded dynamic constrained arrays (using Subst_Base_Type!)
   function Type_Has_Dyn_Arr
     (Ctx   : Context;
      T     : TREE;
      Depth : Natural := 0) return Boolean
   is
      TI : Type_Info;
      BT : TREE;

      function CL_Has_Dyn (CL : TREE) return Boolean is
         Found : Boolean := False;

         procedure Check_Comp (CID : TREE; Var_Decl : TREE) is
            pragma Unreferenced (Var_Decl);
         begin
            if not Found and then Type_Has_Dyn_Arr (Ctx, Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID)), Depth + 1) then
               Found := True;
            end if;
         end Check_Comp;
         procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp_Id => Check_Comp);
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
            return False;
         end if;
         Walk_Comps (CL);
         if Found then
            return True;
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
     (Ctx               : Context;
      Desc_Ptr          : String;
      Arr_T             : TREE;
      ATI               : Type_Info;
      Firsts            : out Str_Array_4;
      Lasts             : out Str_Array_4;
      Tot64             : out Unbounded_String;
      DataP             : out Unbounded_String;
      Desc_Al           : Natural := 8;
      Check_Base_Bounds : Boolean := True;
      Allow_Stack_Alloc : Boolean := False)
   is
      ETI        : constant Type_Info := Get_Type_Info (Ctx, ATI.Elem_Type);
      EAl        : constant Natural := Elem_Storage_Align (Ctx, ETI);
      ESz        : constant Natural := Elem_Storage_Size (Ctx, ETI);
      ND_A       : constant Natural := Max_Nat (1, Min_Nat (ATI.NDims, Max_Array_Dims));
      Desc_Ty    : constant String := Get_Arr_Desc_Type (Ctx, ND_A);
      Byt        : Unbounded_String;
      Loc_Fs     : Str_Array_4;
      Loc_Ls     : Str_Array_4;
      Loc_T      : Unbounded_String;
      Loc_DP     : Unbounded_String;
      Use_Stack  : Boolean := False;
      Static_Byt : Natural := 0;
   begin
      for D_I in 1 .. ND_A loop
         Emit_Index_Bounds (Ctx, ATI.Dims (D_I).Idx_Type, Loc_Fs (D_I), Loc_Ls (D_I));
         if Check_Base_Bounds and then Ctx.Enable_Checks then
            declare
               BA  : constant TREE := Subst_Base_Type (Ctx, Arr_T);
               BTI : Type_Info := ATI;
            begin
               if not Is_Void_Tree (BA) and then KIND (BA) = DN_ARRAY then
                  BTI := Get_Type_Info (Ctx, BA);
               end if;
               if D_I <= BTI.NDims and then not Is_Void_Tree (BTI.Dims (D_I).Idx_Type) then
                  Emit_Non_Null_Index_Check (Ctx, To_String (Loc_Fs (D_I)), To_String (Loc_Ls (D_I)), BTI.Dims (D_I).Idx_Type);
               end if;
            end;
         end if;
      end loop;
      Emit_Array_Byte_Size_I64 (Ctx, Loc_Fs, Loc_Ls, ND_A, ESz, Loc_T, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
      if Allow_Stack_Alloc then
         declare
            BV     : Integer_64 := 0;
            BO     : Boolean := False;
            All_St : Boolean := True;
            Tot_St : Integer_64 := 1;
            St_Byt : Integer_64 := 0;
         begin
            Try_Parse_I64_Lit (To_String (Byt), BV, BO);
            if BO and then BV >= 0 and then BV <= Integer_64 (Array_Stack_Buf_Limit (Ctx)) then
               Use_Stack  := True;
               Static_Byt := Max_Nat (Max_Nat (1, EAl), Natural (BV));
            else
               for D_I in 1 .. ND_A loop
                  declare
                     IT_D : constant TREE := Subst_Resolve_Type (Ctx, ATI.Dims (D_I).Idx_Type);
                     St_D : Boolean := False;
                     Lo_D, Hi_D : Integer_64 := 0;
                  begin
                     if not Is_Void_Tree (IT_D) and then not Has_Saved_Type_Range (Ctx, IT_D) then
                        Get_Discrete_Bounds_Ctx (Ctx, IT_D, St_D, Lo_D, Hi_D);
                     end if;
                     if not St_D then
                        All_St := False;
                        exit;
                     elsif Hi_D < Lo_D then
                        Tot_St := 0;
                     elsif Lo_D >= 0 or else Hi_D <= Integer_64'Last + Lo_D then
                        declare
                           Span_D : constant Integer_64 := Hi_D - Lo_D;
                        begin
                           if Span_D >= Integer_64 (Array_Stack_Buf_Limit (Ctx)) then
                              All_St := False;
                              exit;
                           elsif Tot_St > 0 then
                              if Tot_St > Integer_64 (Array_Stack_Buf_Limit (Ctx)) / (Span_D + 1) + 1 then
                                 All_St := False;
                                 exit;
                              end if;
                              Tot_St := Tot_St * (Span_D + 1);
                           end if;
                        end;
                     else
                        All_St := False;
                        exit;
                     end if;
                  end;
               end loop;
               if All_St then
                  if ATI.Is_Bit_Packed then
                     St_Byt := (Tot_St + 7) / 8;
                  elsif Tot_St <= Integer_64 (Array_Stack_Buf_Limit (Ctx)) / Integer_64 (Max_Nat (1, ESz)) then
                     St_Byt := Tot_St * Integer_64 (Max_Nat (1, ESz));
                  else
                     All_St := False;
                  end if;
               end if;
               if All_St and then St_Byt >= 0 and then St_Byt <= Integer_64 (Array_Stack_Buf_Limit (Ctx)) then
                  Use_Stack  := True;
                  Static_Byt := Max_Nat (Max_Nat (1, EAl), Natural (St_Byt));
               end if;
            end if;
         end;
      end if;
      if Use_Stack then
         declare
            Buf : constant String := Next_Reg (Ctx.E, "dab");
         begin
            Emit_Entry_Alloca (Ctx.E, Buf & " = alloca array(" & Img (Static_Byt) & ", i8), align " & Img (EAl));
            Loc_DP := To_Unbounded_String (Buf);
         end;
      else
         Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "da"), "ptr", Loc_DP);
      end if;
      Emit_Store_Arr_Desc (Ctx, Desc_Ptr, To_String (Loc_DP), Loc_Fs, Loc_Ls, ND_A,
        Desc_Ty => Desc_Ty, Align => Max_Nat (1, Min_Nat (Target_Arr_Desc_Align (Ctx), Desc_Al)));
      Firsts := Loc_Fs;
      Lasts  := Loc_Ls;
      Tot64  := Loc_T;
      DataP  := Loc_DP;
   end Emit_Alloc_And_Store_Dyn_Arr_Desc;

   -- Unified generic walker over composites containing embedded dynamic constrained arrays
   -- (shared by deep-copy, Sequential_IO read/write, Direct_IO flat sizing, and Direct_IO pack/unpack).
   generic
      Prefix : String;
      with procedure On_Dyn_Arr
        (Ctx          : Context;
         Arr_Desc_Ptr : String;
         Arr_T        : TREE;
         ATI          : Type_Info;
         Desc_Al      : Natural;
         Data_Ptr_Out : out Unbounded_String;
         Tot64_Out    : out Unbounded_String);
   procedure Walk_Dyn_Arr_Composite
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Max_Align : Natural := 8);

   procedure Walk_Dyn_Arr_Composite
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Max_Align : Natural := 8)
   is
      CTI_Top : constant Type_Info := Get_Type_Info (Ctx, Elem_Type);

      procedure Walk_Array_Elems
        (Base_Ptr  : String;
         Count_I64 : String;
         Sub_Elem  : TREE;
         Elem_Sz   : Natural;
         El_Al     : Natural;
         Loop_Pfx  : String)
      is
         procedure On_El (C : Context; IR : String) is
            Off_R : constant String := Next_Reg (C.E, Loop_Pfx & "o");
            EP_R  : constant String := Next_Reg (C.E, Loop_Pfx & "p");
         begin
            Emit_Inst (C.E, Off_R & " = mul.i64 " & IR & ", " & Img (Elem_Sz));
            Emit_Inst (C.E, EP_R & " = ptr_add.i64 " & Base_Ptr & ", " & Off_R & " [inbounds]");
            Walk_Dyn_Arr_Composite (C, EP_R, Sub_Elem, Max_Align => El_Al);
         end On_El;
         procedure Run_Loop is new Emit_Counted_I64_Loop (On_Iter => On_El);
      begin
         Run_Loop (Ctx, Count_I64, Loop_Pfx);
      end Walk_Array_Elems;

      procedure Walk_Rec_CL (Rec_P : String; Rec_Pir : String; Rec_T : TREE; CL : TREE; Cur_Al : Natural) is
         procedure Visit_Comp (CID : TREE; Var_Decl : TREE) is
            pragma Unreferenced (Var_Decl);
            CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
            CK : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Rec_T, Canonical_Def (CID));
         begin
            if Field_Maps.Contains (Ctx.Fields, CK) and then Type_Has_Dyn_Arr (Ctx, CT) then
               declare
                  FE : constant Field_Entry := Field_Maps.Element (Ctx.Fields, CK);
                  FP : constant String := Emit_Field_Addr (Ctx, Rec_P, Rec_Pir, FE, Prefix & "fp");
                  FA : constant Natural := Max_Nat (1, Min_Nat (Cur_Al, Natural (Sel_Int (FE.Has_Explicit_Offset, 1, 8))));
               begin
                  Walk_Dyn_Arr_Composite (Ctx, FP, CT, Max_Align => FA);
               end;
            end if;
         end Visit_Comp;
         procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp_Id => Visit_Comp);
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
            return;
         end if;
         Walk_Comps (CL);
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
                  if Field_Maps.Contains (Ctx.Fields, DK) then
                     declare
                        DFE   : constant Field_Entry := Field_Maps.Element (Ctx.Fields, DK);
                        DT_A  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
                        DTI_D : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                        D64   : constant String := Emit_Load_Field_I64 (Ctx, Rec_P, Rec_Pir, DFE, DT_A, DTI_D, Max_Align => Cur_Al);
                        procedure Handle_Var (C : Context; VCL : TREE) is
                           pragma Unreferenced (C);
                        begin
                           Walk_Rec_CL (Rec_P, Rec_Pir, Rec_T, VCL, Cur_Al);
                        end Handle_Var;
                        procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                     begin
                        Dispatch_V (Ctx, VP, D64, DT_A, Prefix & "v");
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
            EAl   : constant Natural := Elem_Storage_Align (Ctx, ETI);
            ESz   : constant Natural := Elem_Storage_Size (Ctx, ETI);
            DataP : Unbounded_String;
            Tot64 : Unbounded_String;
         begin
            On_Dyn_Arr (Ctx, Elem_Ptr, Elem_Type, CTI_Top, Max_Align, DataP, Tot64);
            if Is_DE or else Type_Has_Dyn_Arr (Ctx, CTI_Top.Elem_Type) then
               Walk_Array_Elems (To_String (DataP), To_String (Tot64), CTI_Top.Elem_Type, ESz,
                 Natural (Sel_Int (Is_DE, Integer (Target_Arr_Desc_Align (Ctx)), Integer (EAl))), Prefix & "a");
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
            ETI         : constant Type_Info := Get_Type_Info (Ctx, CTI_Top.Elem_Type);
            ESz         : constant Natural := Elem_Storage_Size (Ctx, ETI);
            Total_Elems : Integer_64;
            St_Ok       : Boolean;
         begin
            Cg_Expr_Arrays.Static_Array_Total_Elems (CTI_Top, Total_Elems, St_Ok);
            if St_Ok and then Total_Elems > 0 then
               declare
                  El_Al : Natural := Max_Align;
               begin
                  if not (ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic) then
                     El_Al := Max_Nat (1, Min_Nat (Max_Align, Max_Nat (1, ETI.Align)));
                  end if;
                  Walk_Array_Elems (Elem_Ptr, Img (Long_Integer (Total_Elems)), CTI_Top.Elem_Type, ESz, El_Al, Prefix & "f");
               end;
            end if;
         end;
      end if;
   end Walk_Dyn_Arr_Composite;

   procedure Emit_Deep_Copy_Elem_At
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Max_Align : Natural := 8)
   is
      procedure Clone_Dyn_Arr
        (C            : Context;
         Arr_Desc_Ptr : String;
         Arr_T        : TREE;
         ATI          : Type_Info;
         Desc_Al      : Natural;
         Data_Ptr_Out : out Unbounded_String;
         Tot64_Out    : out Unbounded_String)
      is
         ETI  : constant Type_Info := Get_Type_Info (C, ATI.Elem_Type);
         EAl  : constant Natural := Elem_Storage_Align (C, ETI);
         ESz  : constant Natural := Elem_Storage_Size (C, ETI);
         ND_A : constant Natural := Max_Nat (1, Min_Nat (ATI.NDims, Max_Array_Dims));
         D_Ty : constant String := Get_Arr_Desc_Type (C, ND_A);
         DAl  : constant Natural := Max_Nat (1, Min_Nat (Target_Ptr_Align (C), Desc_Al));
         Orig : Expr_Val;
         Byt  : Unbounded_String;
         NewP : Unbounded_String;
         P0   : constant String := Next_Reg (C.E, "dcp0");
      begin
         Emit_Unpack_Arr_Desc (C, Arr_Desc_Ptr, Arr_T, Orig, Desc_Ty => D_Ty, Align => DAl);
         Emit_Array_Byte_Size_I64 (C, Orig.First_Regs, Orig.Last_Regs, ND_A, ESz, Tot64_Out, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
         Emit_Call_Or_Invoke (C, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (C, To_String (Byt), EAl, "dc"), "ptr", NewP);
         Emit_Inst (C.E, "memcpy " & To_String (NewP) & ", " & To_String (Orig.Reg) & ", " & To_String (Byt) & ", align " & Img (EAl));
         Emit_Inst (C.E, P0 & " = field_ptr " & D_Ty & ", " & Arr_Desc_Ptr & ", 0");
         Emit_Inst (C.E, "store.ptr " & To_String (NewP) & ", " & P0 & ", align " & Img (DAl));
         Data_Ptr_Out := NewP;
      end Clone_Dyn_Arr;

      procedure Walk is new Walk_Dyn_Arr_Composite (Prefix => "dc", On_Dyn_Arr => Clone_Dyn_Arr);
   begin
      Walk (Ctx, Elem_Ptr, Elem_Type, Max_Align);
   end Emit_Deep_Copy_Elem_At;

   -- =========================================================================
   -- Deep Serialization for Sequential_IO & Direct_IO (LRM 14.2.2, 14.2.4)
   -- =========================================================================

   procedure Emit_Bio_Seq_Deep_Dyn_Arrays
     (Ctx       : Context;
      File_Ptr  : String;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Is_Write  : Boolean;
      Max_Align : Natural := 8)
   is
      procedure Handle_Dyn_Arr
        (C            : Context;
         Arr_Desc_Ptr : String;
         Arr_T        : TREE;
         ATI          : Type_Info;
         Desc_Al      : Natural;
         Data_Ptr_Out : out Unbounded_String;
         Tot64_Out    : out Unbounded_String)
      is
         ETI     : constant Type_Info := Get_Type_Info (C, ATI.Elem_Type);
         EAl     : constant Natural := Elem_Storage_Align (C, ETI);
         ESz     : constant Natural := Elem_Storage_Size (C, ETI);
         ND_A    : constant Natural := Max_Nat (1, Min_Nat (ATI.NDims, Max_Array_Dims));
         D_Ty    : constant String := Get_Arr_Desc_Type (C, ND_A);
         DAl     : constant Natural := Max_Nat (1, Min_Nat (Target_Ptr_Align (C), Desc_Al));
         Bnd_Ptr : constant String := Next_Reg (C.E, "bsbp");
         Bnd_Sz  : constant String := Img (Long_Integer (ND_A * 16));
         Desc_V  : Expr_Val;
         Loc_Tot : Unbounded_String;
         Byt     : Unbounded_String;
         Loc_DP  : Unbounded_String;
         Dummy   : Unbounded_String;
      begin
         Emit_Inst (C.E, Bnd_Ptr & " = field_ptr " & D_Ty & ", " & Arr_Desc_Ptr & ", 1");
         if Is_Write then
            Emit_Unpack_Arr_Desc (C, Arr_Desc_Ptr, Arr_T, Desc_V, Desc_Ty => D_Ty, Align => Desc_Al);
            Emit_Array_Byte_Size_I64 (C, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Loc_Tot, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
            Emit_Call_Or_Invoke (C, "@__ada_seq_write", File_Ptr & ", " & Bnd_Ptr & ", " & Bnd_Sz, "", Dummy);
            declare
               LP : constant String := Next_Reg (C.E, "bslp");
            begin
               Emit_Entry_Alloca (C.E, LP & " = alloca i64, align " & Al_I64 (C));
               Emit_Inst (C.E, "store.i64 " & To_String (Loc_Tot) & ", " & LP & ", align " & Al_I64 (C));
               Emit_Call_Or_Invoke (C, "@__ada_seq_write_framed_nd",
                 File_Ptr & ", " & To_String (Desc_V.Reg) & ", 1, " & LP & ", " & To_String (Byt), "", Dummy);
            end;
            Tot64_Out    := Loc_Tot;
            Data_Ptr_Out := Desc_V.Reg;
         else
            Emit_Call_Or_Invoke (C, "@__ada_seq_read", File_Ptr & ", " & Bnd_Ptr & ", " & Bnd_Sz, "", Dummy);
            Emit_Unpack_Arr_Desc (C, Arr_Desc_Ptr, Arr_T, Desc_V, Desc_Ty => D_Ty, Align => Desc_Al);
            Emit_Array_Byte_Size_I64 (C, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Loc_Tot, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
            Emit_Call_Or_Invoke (C, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (C, To_String (Byt), EAl, "bs"), "ptr", Loc_DP);
            declare
               LP : constant String := Next_Reg (C.E, "bslp");
            begin
               Emit_Entry_Alloca (C.E, LP & " = alloca i64, align " & Al_I64 (C));
               Emit_Inst (C.E, "store.i64 " & To_String (Loc_Tot) & ", " & LP & ", align " & Al_I64 (C));
               Emit_Call_Or_Invoke (C, "@__ada_seq_read_framed_nd",
                 File_Ptr & ", " & To_String (Loc_DP) & ", 1, " & LP & ", " & To_String (Byt), "", Dummy);
            end;
            Tot64_Out := Loc_Tot;
            declare
               P0 : constant String := Next_Reg (C.E, "bsp0");
            begin
               Emit_Inst (C.E, P0 & " = field_ptr " & D_Ty & ", " & Arr_Desc_Ptr & ", 0");
               Emit_Inst (C.E, "store.ptr " & To_String (Loc_DP) & ", " & P0 & ", align " & Img (DAl));
            end;
            Data_Ptr_Out := Loc_DP;
         end if;
      end Handle_Dyn_Arr;

      procedure Walk is new Walk_Dyn_Arr_Composite (Prefix => "bs", On_Dyn_Arr => Handle_Dyn_Arr);
   begin
      Walk (Ctx, Elem_Ptr, Elem_Type, Max_Align);
   end Emit_Bio_Seq_Deep_Dyn_Arrays;

   procedure Compute_Bio_Flat_Max_Extra
     (Ctx           : Context;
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
      Empty_Discs : Disc_Bound_Arr;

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
            Loc_Ext  : Integer_64 := 0;
            Loc_Stat : Boolean := True;
            Loc_Unb  : Boolean := False;

            procedure Visit_Comp (CID : TREE; Var_Decl : TREE) is
               pragma Unreferenced (Var_Decl);
               CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
            begin
               if Loc_Unb or else not Loc_Stat then
                  return;
               end if;
               if Type_Has_Dyn_Arr (Ctx, CT) then
                  declare
                     CE : Integer_64;
                     CS, CU : Boolean;
                  begin
                     Walk_Type (CT, R_Discs, RN_D, CE, CS, CU);
                     if CU then
                        Loc_Unb := True;
                     elsif not CS then
                        Loc_Stat := False;
                     elsif CE > Max_Cap - Loc_Ext then
                        Loc_Unb := True;
                     else
                        Loc_Ext := Loc_Ext + CE;
                     end if;
                  end;
               end if;
            end Visit_Comp;
            procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp_Id => Visit_Comp);
         begin
            CL_Ext  := 0;
            CL_Stat := True;
            CL_Unb  := False;
            if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then
               return;
            end if;
            Walk_Comps (CL);
            if Loc_Unb or else not Loc_Stat then
               CL_Ext  := Loc_Ext;
               CL_Stat := Loc_Stat;
               CL_Unb  := Loc_Unb;
               return;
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
                                 CL_Ext  := Loc_Ext;
                                 CL_Stat := Loc_Stat;
                                 CL_Unb  := True;
                                 return;
                              elsif not VS then
                                 CL_Ext  := Loc_Ext;
                                 CL_Stat := False;
                                 CL_Unb  := Loc_Unb;
                                 return;
                              elsif VE > VMax then
                                 VMax := VE;
                              end if;
                           end;
                        end if;
                     end loop;
                     if VMax > Max_Cap - Loc_Ext then
                        CL_Ext  := Loc_Ext;
                        CL_Stat := Loc_Stat;
                        CL_Unb  := True;
                        return;
                     end if;
                     Loc_Ext := Loc_Ext + VMax;
                  end;
               end if;
            end;
            CL_Ext  := Loc_Ext;
            CL_Stat := Loc_Stat;
            CL_Unb  := Loc_Unb;
         end Walk_Rec_CL;
      begin
         Extra   := 0;
         Stat_Ok := True;
         Unb     := False;
         if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic then
            declare
               ETI       : constant Type_Info := Get_Type_Info (Ctx, CTI.Elem_Type);
               Is_DE     : constant Boolean := ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic;
               ESz       : constant Integer_64 := Integer_64 (Elem_Storage_Size (Ctx, ETI));
               ND_A      : constant Natural := Max_Nat (1, Min_Nat (CTI.NDims, Max_Array_Dims));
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
                     Dim_Ovf : Boolean := False;
                     procedure Compute_Capped_Len (Lo_V, Hi_V : Integer_64; Len_Out : out Integer_64; Ovf_Out : out Boolean) is
                     begin
                        Len_Out := 0;
                        Ovf_Out := False;
                        if Hi_V >= Lo_V then
                           if Lo_V < 0 and then Hi_V > Integer_64'Last + Lo_V then
                              Ovf_Out := True;
                              return;
                           end if;
                           declare
                              Diff : constant Integer_64 := Hi_V - Lo_V;
                           begin
                              if Diff >= Max_Cap then
                                 Ovf_Out := True;
                                 return;
                              end if;
                              Len_Out := Diff + 1;
                           end;
                        end if;
                     end Compute_Capped_Len;
                  begin
                     if CTI.Dims (D_I).Is_Static then
                        Compute_Capped_Len (CTI.Dims (D_I).First, CTI.Dims (D_I).Last, Dim_Len, Dim_Ovf);
                        if Dim_Ovf then
                           Unb := True;
                           return;
                        end if;
                     else
                        declare
                           IT       : constant TREE := Subst_Resolve_Type (Ctx, CTI.Dims (D_I).Idx_Type);
                           St       : Boolean := False;
                           F_V, L_V : Integer_64 := 0;
                        begin
                           Get_Discrete_Bounds (IT, St, F_V, L_V);
                           if St then
                              Compute_Capped_Len (F_V, L_V, Dim_Len, Dim_Ovf);
                              if Dim_Ovf then
                                 Unb := True;
                                 return;
                              end if;
                           elsif not Is_Void_Tree (IT) and then (KIND (IT) = DN_INTEGER or else KIND (IT) = DN_ENUMERATION)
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
                                 Compute_Capped_Len (FLo, LHi, Dim_Len, Dim_Ovf);
                                 if Dim_Ovf then
                                    Unb := True;
                                    return;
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
                        CL : SEQ_TYPE := MAKE;
                        DD, CE : TREE;
                     begin
                        if Is_Con and then not Is_Void_Tree (D (SM_NORMALIZED_DSCRMT_S, RT)) then
                           CL := LIST (D (SM_NORMALIZED_DSCRMT_S, RT));
                        end if;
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
               St_Ok       : Boolean;
            begin
               Cg_Expr_Arrays.Static_Array_Total_Elems (CTI, Total_Elems, St_Ok);
               if not St_Ok then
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
   begin
      Walk_Type (Elem_Type, Empty_Discs, 0, Max_Extra, Is_Static_Max, Is_Unbounded);
   end Compute_Bio_Flat_Max_Extra;

   procedure Emit_Bio_Flat_Dyn_Size
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Acc_Ptr   : String;
      Max_Align : Natural := 8)
   is
      procedure Add_Acc (C : Context; Delta_Reg : String) is
         OldV : constant String := Next_Reg (C.E, "bfso");
         NewV : constant String := Next_Reg (C.E, "bfsn");
      begin
         Emit_Inst (C.E, OldV & " = load.i64 " & Acc_Ptr & ", align " & Al_I64 (C));
         Emit_Inst (C.E, NewV & " = add.i64 " & OldV & ", " & Delta_Reg);
         Emit_Inst (C.E, "store.i64 " & NewV & ", " & Acc_Ptr & ", align " & Al_I64 (C));
      end Add_Acc;

      procedure Handle_Dyn_Arr
        (C            : Context;
         Arr_Desc_Ptr : String;
         Arr_T        : TREE;
         ATI          : Type_Info;
         Desc_Al      : Natural;
         Data_Ptr_Out : out Unbounded_String;
         Tot64_Out    : out Unbounded_String)
      is
         ETI  : constant Type_Info := Get_Type_Info (C, ATI.Elem_Type);
         ESz  : constant Natural := Elem_Storage_Size (C, ETI);
         ND_A : constant Natural := Max_Nat (1, Min_Nat (ATI.NDims, Max_Array_Dims));
         DAl  : constant Natural := Max_Nat (1, Min_Nat (Target_Arr_Desc_Align (C), Desc_Al));
         Desc : Expr_Val;
         Byt  : Unbounded_String;
      begin
         Emit_Unpack_Arr_Desc (C, Arr_Desc_Ptr, Arr_T, Desc, Desc_Ty => Get_Arr_Desc_Type (C, ND_A), Align => DAl);
         Emit_Array_Byte_Size_I64 (C, Desc.First_Regs, Desc.Last_Regs, ND_A, ESz, Tot64_Out, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
         Add_Acc (C, Img (Long_Integer (ND_A * 16)));
         Add_Acc (C, To_String (Byt));
         Data_Ptr_Out := Desc.Reg;
      end Handle_Dyn_Arr;

      procedure Walk is new Walk_Dyn_Arr_Composite (Prefix => "bfs", On_Dyn_Arr => Handle_Dyn_Arr);

      -- Type-only mode (Elem_Ptr = ""): computes the exact same ND*16 + Byt flat size
      -- for Direct_IO Create/Open before an instance exists, including constrained variant parts.
      procedure Walk_Type_Only (T_In : TREE; Mult_R : String; Depth : Natural := 0) is
         RT_X : constant TREE := Subst_Resolve_Type (Ctx, T_In);
         TI_X : constant Type_Info := Get_Type_Info (Ctx, RT_X);
      begin
         if Is_Void_Tree (RT_X) or else Depth > 8 or else not Type_Has_Dyn_Arr (Ctx, RT_X) then
            return;
         end if;
         if TI_X.Kind = TK_Constrained_Array and then TI_X.Is_Dynamic then
            declare
               ETI_X        : constant Type_Info := Get_Type_Info (Ctx, TI_X.Elem_Type);
               ESz_X        : constant Natural := Elem_Storage_Size (Ctx, ETI_X);
               ND_X         : constant Natural := Max_Nat (1, Min_Nat (TI_X.NDims, Max_Array_Dims));
               Fs, Ls       : Str_Array_4;
               Tot_X, Byt_X : Unbounded_String;
               Per_A        : constant String := Next_Reg (Ctx.E, "btpa");
               Mul_B        : constant String := Next_Reg (Ctx.E, "btmb");
            begin
               for D_I in 1 .. ND_X loop
                  Emit_Index_Bounds (Ctx, TI_X.Dims (D_I).Idx_Type, Fs (D_I), Ls (D_I));
               end loop;
               Emit_Array_Byte_Size_I64 (Ctx, Fs, Ls, ND_X, ESz_X, Tot_X, Byt_X, Is_Bit_Packed => TI_X.Is_Bit_Packed);
               Emit_Inst (Ctx.E, Per_A & " = add.i64 " & To_String (Byt_X) & ", " & Img (Long_Integer (ND_X * 16)));
               Emit_Inst (Ctx.E, Mul_B & " = mul.i64 " & Per_A & ", " & Mult_R);
               Add_Acc (Ctx, Mul_B);
               if Type_Has_Dyn_Arr (Ctx, TI_X.Elem_Type) then
                  declare
                     Sub_M : constant String := Next_Reg (Ctx.E, "btsm");
                  begin
                     Emit_Inst (Ctx.E, Sub_M & " = mul.i64 " & To_String (Tot_X) & ", " & Mult_R);
                     Walk_Type_Only (TI_X.Elem_Type, Sub_M, Depth + 1);
                  end;
               end if;
            end;
         elsif TI_X.Kind = TK_Constrained_Array then
            declare
               Tot_S : Integer_64;
               St_Ok : Boolean;
            begin
               Cg_Expr_Arrays.Static_Array_Total_Elems (TI_X, Tot_S, St_Ok);
               if St_Ok and then Tot_S > 0 then
                  declare
                     Sub_M : constant String := Next_Reg (Ctx.E, "btcm");
                  begin
                     Emit_Inst (Ctx.E, Sub_M & " = mul.i64 " & Mult_R & ", " & Img (Long_Integer (Tot_S)));
                     Walk_Type_Only (TI_X.Elem_Type, Sub_M, Depth + 1);
                  end;
               end if;
            end;
         elsif TI_X.Kind = TK_Record then
            declare
               BT_X : constant TREE := Subst_Base_Type (Ctx, RT_X);

               procedure Walk_CL_Only (CL_N : TREE) is
                  VP_N : TREE;
                  procedure On_Comp (Comp_Id : TREE; Var_Decl : TREE) is
                     pragma Unreferenced (Var_Decl);
                  begin
                     Walk_Type_Only (Subst_Tree (Ctx, D (SM_OBJ_TYPE, Comp_Id)), Mult_R, Depth + 1);
                  end On_Comp;
                  procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp);
               begin
                  if Is_Void_Tree (CL_N) or else KIND (CL_N) /= DN_COMP_LIST then
                     return;
                  end if;
                  Walk_Comps (CL_N);
                  VP_N := D (AS_VARIANT_PART, CL_N);
                  if not Is_Void_Tree (VP_N) and then KIND (VP_N) = DN_VARIANT_PART
                    and then KIND (RT_X) = DN_CONSTRAINED_RECORD
                    and then not Is_Void_Tree (D (SM_DISCRIMINANT_S, BT_X))
                    and then not Is_Void_Tree (D (SM_NORMALIZED_DSCRMT_S, RT_X))
                  then
                     declare
                        D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP_N))));
                        DL    : SEQ_TYPE := LIST (D (SM_DISCRIMINANT_S, BT_X));
                        NCL   : SEQ_TYPE := LIST (D (SM_NORMALIZED_DSCRMT_S, RT_X));
                        DD, CE : TREE;
                        Found_E : TREE := CONST_VOID;
                     begin
                        while not IS_EMPTY (DL) and then Is_Void_Tree (Found_E) loop
                           POP (DL, DD);
                           if KIND (DD) = DN_DSCRMT_DECL then
                              declare
                                 NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                                 DID : TREE;
                              begin
                                 while not IS_EMPTY (NS) loop
                                    POP (NS, DID);
                                    if not IS_EMPTY (NCL) then
                                       POP (NCL, CE);
                                       if Canonical_Def (DID) = D_Def then
                                          Found_E := CE;
                                       end if;
                                    end if;
                                 end loop;
                              end;
                           end if;
                        end loop;
                        if not Is_Void_Tree (Found_E) then
                           declare
                              DT_A : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, D_Def));
                              DV   : constant Expr_Val := Emit_Expr (Ctx, Found_E, DT_A);
                              D64  : constant String := Emit_Int_Convert (Ctx, To_String (DV.Reg), To_String (DV.Pir_Type), "i64",
                                Is_Unsigned => Is_Unsigned_Scalar (DT_A, To_String (DV.Pir_Type)));
                              procedure On_Var (C : Context; VCL : TREE) is
                                 pragma Unreferenced (C);
                              begin
                                 Walk_CL_Only (VCL);
                              end On_Var;
                              procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => On_Var);
                           begin
                              Dispatch_V (Ctx, VP_N, D64, DT_A, "btv");
                           end;
                        end if;
                     end;
                  end if;
               end Walk_CL_Only;
            begin
               if not Is_Void_Tree (BT_X) and then KIND (BT_X) = DN_RECORD then
                  Walk_CL_Only (D (SM_COMP_LIST, BT_X));
               end if;
            end;
         end if;
      end Walk_Type_Only;
   begin
      if Elem_Ptr'Length = 0 then
         declare
            One1 : constant String := Next_Reg (Ctx.E, "btf1");
         begin
            Emit_Inst (Ctx.E, One1 & " = const.i64 1");
            Walk_Type_Only (Elem_Type, One1);
         end;
      else
         Walk (Ctx, Elem_Ptr, Elem_Type, Max_Align);
      end if;
   end Emit_Bio_Flat_Dyn_Size;

   procedure Emit_Bio_Flat_Dyn_Transfer
     (Ctx       : Context;
      Elem_Ptr  : String;
      Elem_Type : TREE;
      Flat_Buf  : String;
      Off_Ptr   : String;
      Is_Pack   : Boolean;
      Max_Align : Natural := 8)
   is
      procedure Advance_Flat (C : Context; Bytes_Reg : String; Cur_Ptr_Out : out Unbounded_String) is
         CurO : constant String := Next_Reg (C.E, "bfo");
         PtrR : constant String := Next_Reg (C.E, "bfp");
         NxtO : constant String := Next_Reg (C.E, "bfn");
      begin
         Emit_Inst (C.E, CurO & " = load.i64 " & Off_Ptr & ", align " & Al_I64 (C));
         Emit_Inst (C.E, PtrR & " = ptr_add.i64 " & Flat_Buf & ", " & CurO & " [inbounds]");
         Emit_Inst (C.E, NxtO & " = add.i64 " & CurO & ", " & Bytes_Reg);
         Emit_Inst (C.E, "store.i64 " & NxtO & ", " & Off_Ptr & ", align " & Al_I64 (C));
         Cur_Ptr_Out := To_Unbounded_String (PtrR);
      end Advance_Flat;

      procedure Handle_Dyn_Arr
        (C            : Context;
         Arr_Desc_Ptr : String;
         Arr_T        : TREE;
         ATI          : Type_Info;
         Desc_Al      : Natural;
         Data_Ptr_Out : out Unbounded_String;
         Tot64_Out    : out Unbounded_String)
      is
         ETI     : constant Type_Info := Get_Type_Info (C, ATI.Elem_Type);
         EAl     : constant Natural := Elem_Storage_Align (C, ETI);
         ESz     : constant Natural := Elem_Storage_Size (C, ETI);
         ND_A    : constant Natural := Max_Nat (1, Min_Nat (ATI.NDims, Max_Array_Dims));
         D_Ty    : constant String := Get_Arr_Desc_Type (C, ND_A);
         DAl     : constant Natural := Max_Nat (1, Min_Nat (Target_Ptr_Align (C), Desc_Al));
         Bnd_Ptr : constant String := Next_Reg (C.E, "bftb");
         Bnd_Sz  : constant String := Img (Long_Integer (ND_A * 16));
         FP_Bnd  : Unbounded_String;
         FP_Dat  : Unbounded_String;
         Loc_DP  : Unbounded_String;
         Desc_V  : Expr_Val;
         Byt     : Unbounded_String;
      begin
         Emit_Inst (C.E, Bnd_Ptr & " = field_ptr " & D_Ty & ", " & Arr_Desc_Ptr & ", 1");
         Advance_Flat (C, Bnd_Sz, FP_Bnd);
         if Is_Pack then
            Emit_Inst (C.E, "memcpy " & To_String (FP_Bnd) & ", " & Bnd_Ptr & ", " & Bnd_Sz & ", align 1");
            Emit_Unpack_Arr_Desc (C, Arr_Desc_Ptr, Arr_T, Desc_V, Desc_Ty => D_Ty, Align => Desc_Al);
            Emit_Array_Byte_Size_I64 (C, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Tot64_Out, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
            Advance_Flat (C, To_String (Byt), FP_Dat);
            Emit_Inst (C.E, "memcpy " & To_String (FP_Dat) & ", " & To_String (Desc_V.Reg) & ", " & To_String (Byt) & ", align 1");
            Data_Ptr_Out := Desc_V.Reg;
         else
            Emit_Inst (C.E, "memcpy " & Bnd_Ptr & ", " & To_String (FP_Bnd) & ", " & Bnd_Sz & ", align 1");
            Emit_Unpack_Arr_Desc (C, Arr_Desc_Ptr, Arr_T, Desc_V, Desc_Ty => D_Ty, Align => Desc_Al);
            Emit_Array_Byte_Size_I64 (C, Desc_V.First_Regs, Desc_V.Last_Regs, ND_A, ESz, Tot64_Out, Byt, Is_Bit_Packed => ATI.Is_Bit_Packed);
            Advance_Flat (C, To_String (Byt), FP_Dat);
            Emit_Call_Or_Invoke (C, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (C, To_String (Byt), EAl, "bft"), "ptr", Loc_DP);
            Emit_Inst (C.E, "memcpy " & To_String (Loc_DP) & ", " & To_String (FP_Dat) & ", " & To_String (Byt) & ", align 1");
            declare
               P0 : constant String := Next_Reg (C.E, "bftp0");
            begin
               Emit_Inst (C.E, P0 & " = field_ptr " & D_Ty & ", " & Arr_Desc_Ptr & ", 0");
               Emit_Inst (C.E, "store.ptr " & To_String (Loc_DP) & ", " & P0 & ", align " & Img (DAl));
            end;
            Data_Ptr_Out := Loc_DP;
         end if;
      end Handle_Dyn_Arr;

      procedure Walk is new Walk_Dyn_Arr_Composite (Prefix => "bft", On_Dyn_Arr => Handle_Dyn_Arr);
   begin
      Walk (Ctx, Elem_Ptr, Elem_Type, Max_Align);
   end Emit_Bio_Flat_Dyn_Transfer;

   procedure Emit_Copy_Composite
     (Ctx         : Context;
      Dst_Ptr     : String;
      Src         : Expr_Val;
      Dst_Type    : TREE;
      Max_Align   : Natural := 8;
      Dst_Bit_Off : String := "";
      No_Alias    : Boolean := False)
   is
      DTI        : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
      Src_Al     : constant Natural := Natural (Sel_Int (Src.Align > 0, Integer (Src.Align), Integer (Max_Align)));
      Cl_Al      : constant Natural := Max_Nat (1, Min_Nat (Min_Nat (Max_Nat (1, DTI.Align), Max_Align), Src_Al));
      Use_Memcpy : constant Boolean := No_Alias or else Src.Is_Fresh_Tmp;
      Copy_Op    : constant String := Sel_Str (Use_Memcpy, "memcpy", "memmove");
      St_Tot     : Integer_64 := 0;
      St_Ok      : Boolean := False;
   begin
      if DTI.Kind = TK_Constrained_Array and then not DTI.Is_Dynamic then
         -- Static null constrained array (Last < First) has padded Byte_Size > 0; never read/write past bounds!
         Cg_Expr_Arrays.Static_Array_Total_Elems (DTI, St_Tot, St_Ok);
         if St_Ok and then St_Tot = 0 then
            return;
         end if;
      end if;
      if DTI.Is_Bit_Packed or else (Src.Is_Bit_Packed and then Length (Src.Bit_Idx_Reg) > 0) or else Dst_Bit_Off'Length > 0 then
         declare
            PW_B : constant Natural := Small_Packed_Word_Bytes (Ctx, DTI);
         begin
            if PW_B > 0 and then St_Ok and then St_Tot = Integer_64 (PW_B * 8)
              and then Dst_Bit_Off'Length = 0 and then Length (Src.Bit_Idx_Reg) = 0
            then
               declare
                  WT    : constant String :=
                    Sel_Str (PW_B = 1, "i8",
                      Sel_Str (PW_B = 2, "i16",
                        Sel_Str (PW_B = 4, "i32", "i64")));
                  S_Al  : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, PW_B), Max_Nat (1, Src_Al));
                  D_Al  : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, PW_B), Max_Nat (1, Min_Nat (Max_Nat (1, DTI.Align), Max_Align)));
                  Tmp_W : constant String := Next_Reg (Ctx.E, "pbcw");
               begin
                  Emit_Inst (Ctx.E, Tmp_W & " = load." & WT & " " & To_String (Src.Reg) & ", align " & Img (S_Al));
                  Emit_Inst (Ctx.E, "store." & WT & " " & Tmp_W & ", " & Dst_Ptr & ", align " & Img (D_Al));
                  return;
               end;
            end if;
         end;
         declare
            ND     : constant Natural := Max_Nat (1, Min_Nat (Natural (Sel_Int (DTI.NDims > 0, Integer (DTI.NDims), 1)), Max_Array_Dims));
            SF, SL : Str_Array_4;
            Tot64  : Unbounded_String;
            Byt    : Unbounded_String;
         begin
            if DTI.Kind = TK_Constrained_Array and then not DTI.Is_Dynamic and then St_Ok then
               Tot64 := To_Unbounded_String (Emit_Int_Const (Ctx, St_Tot, "i64", "pbcnt"));
            else
               for D_Idx in 1 .. ND loop
                  Get_Array_Dim_Bounds (Ctx, Src, D_Idx, SF (D_Idx), SL (D_Idx));
               end loop;
               Emit_Array_Byte_Size_I64 (Ctx, SF, SL, ND, 1, Tot64, Byt, Is_Bit_Packed => True);
            end if;
            Emit_Packed_Bit_Copy
              (Ctx, Dst_Ptr, Dst_Bit_Off, To_String (Src.Reg), To_String (Src.Bit_Idx_Reg),
               To_String (Tot64), May_Alias => not Use_Memcpy);
            return;
         end;
      end if;
      if DTI.Kind = TK_Record or else (DTI.Kind = TK_Constrained_Array and then not DTI.Is_Dynamic) then
         if DTI.Byte_Size > 0 then
            Emit_Inst (Ctx.E,
              Copy_Op & " " & Dst_Ptr & ", " & To_String (Src.Reg) & ", " &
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
            EAl    : constant Natural := Elem_Storage_Align (Ctx, ETI);
            Mem_Al : constant Natural := Max_Nat (1, Min_Nat (Min_Nat (EAl, Max_Align), Src_Al));
            ESz    : constant Natural := Elem_Storage_Size (Ctx, ETI);
            ND     : constant Natural := Max_Nat (1, Min_Nat (Natural (Sel_Int (DTI.NDims > 0, Integer (DTI.NDims), 1)), Max_Array_Dims));
            SF, SL : Str_Array_4;
            Tot64  : Unbounded_String;
            Byt    : Unbounded_String;
         begin
            for D_Idx in 1 .. ND loop
               Get_Array_Dim_Bounds (Ctx, Src, D_Idx, SF (D_Idx), SL (D_Idx));
            end loop;
            Emit_Array_Byte_Size_I64 (Ctx, SF, SL, ND, ESz, Tot64, Byt, Is_Bit_Packed => DTI.Is_Bit_Packed);
            Emit_Inst (Ctx.E, Copy_Op & " " & Dst_Ptr & ", " & To_String (Src.Reg) & ", " & To_String (Byt) & ", align " & Img (Mem_Al));
            -- Deep-copy any embedded dynamic constrained array components in each copied element!
            if Is_DE or else Type_Has_Dyn_Arr (Ctx, DTI.Elem_Type) then
               declare
                  procedure On_El (C : Context; Idx_R : String) is
                     Off_R : constant String := Next_Reg (C.E, "duco");
                     EP_R  : constant String := Next_Reg (C.E, "ducep");
                  begin
                     Emit_Inst (C.E, Off_R & " = mul.i64 " & Idx_R & ", " & Img (ESz));
                     Emit_Inst (C.E, EP_R & " = ptr_add.i64 " & Dst_Ptr & ", " & Off_R & " [inbounds]");
                     Emit_Deep_Copy_Elem_At (C, EP_R, DTI.Elem_Type, Max_Align => Min_Nat (8, Max_Align));
                  end On_El;
                  procedure Run_Loop is new Emit_Counted_I64_Loop (On_Iter => On_El);
               begin
                  Run_Loop (Ctx, To_String (Tot64), "duc");
               end;
            end if;
         end;
      end if;
   end Emit_Copy_Composite;

   procedure Emit_Init_Record_Agg
     (Ctx       : Context;
      Dst_Ptr   : String;
      Dst_Type  : TREE;
      DTI       : Type_Info;
      Init_Node : TREE;
      Max_Align : Natural)
   is
      package Tree_Vecs is new A83_Vectors (Natural, TREE);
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
                     Tree_Vecs.Append (Comp_Ids, ID);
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
               Lo, Hi   : Integer_64;
               Found_DR : Boolean;
            begin
               Try_Get_Static_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), Lo, Hi, Found_DR);
               return Found_DR and then Val >= Lo and then Val <= Hi;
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
                  DN_Name  : constant TREE := D (AS_NAME, VP);
                  D_Def    : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (DN_Name)));
                  D_Val    : Integer_64 := 0;
                  Has_Val  : Boolean := False;
                  VS       : constant TREE := D (AS_VARIANT_S, VP);
                  VL       : SEQ_TYPE := MAKE;
                  VN       : TREE;
                  Matched  : TREE := CONST_VOID;
                  Others_V : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (VS) then
                     VL := LIST (VS);
                  end if;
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
      begin
         if Field_Maps.Contains (Ctx.Fields, CK) then
            return Emit_Field_Addr (Ctx, Dst_Ptr, To_String (DTI.Pir_Type), Field_Maps.Element (Ctx.Fields, CK), "afp");
         end if;
         declare
            FP : constant String := Next_Reg (Ctx.E, "afp");
         begin
            Emit_Inst (Ctx.E,
              FP & " = field_ptr " & To_String (DTI.Pir_Type) & ", " & Dst_Ptr & ", " & Img (Fallback_Idx));
            return FP;
         end;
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
         Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI.Byte_Size) & ", align " & Img (Max_Nat (1, Min_Nat (Max_Nat (1, DTI.Align), Max_Align))));
      end if;
      Comps := LIST (Norm);
      declare
         Idx : Natural := 0;
      begin
         while not IS_EMPTY (Comps) and then Idx < Natural (Tree_Vecs.Length (Comp_Ids)) loop
            POP (Comps, C_Exp);
            if KIND (C_Exp) = DN_ASSOC or else KIND (C_Exp) = DN_NAMED then
               C_Exp := D (AS_EXP, C_Exp);
            end if;
            declare
               CID   : constant TREE := Tree_Vecs.Element (Comp_Ids, Idx);
               CID_K : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
               CT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
               CTI   : constant Type_Info := Get_Type_Info (Ctx, CT);
               FP    : constant String := Emit_Field_Ptr_For (CID, Idx);
               Ov    : Var_Saved_Overlay;
            begin
               Push_Comp_Saved_Overlay (Ctx, CID_K, CT, CTI, Ov);
               -- LRM 3.7.2(5) / 3.8(4) (03_7-04): Check discriminant-dependent constrained access
               -- component subtype even for null value, without re-evaluating non-discriminant exprs (c37003a).
               declare
                  CT_R     : constant TREE := Subst_Resolve_Type (Ctx, CT);
                  DT_C     : TREE := CONST_VOID;
                  Rec_BT_A : constant TREE := Subst_Base_Type (Ctx, Dst_Type);
               begin
                  if not Is_Void_Tree (CT_R) and then KIND (CT_R) = DN_CONSTRAINED_ACCESS then
                     DT_C := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, CT_R));
                  end if;
                  if not Is_Void_Tree (DT_C)
                    and then not Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, Tree_Key (DT_C))
                    and then not Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Tree_Key (DT_C))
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
                     if Field_Maps.Contains (Ctx.Fields, CK_F) and then Uses_Bitfield_Access (Ctx, Field_Maps.Element (Ctx.Fields, CK_F), CT) then
                        Emit_Bitfield_Store (Ctx, Dst_Ptr, Field_Maps.Element (Ctx.Fields, CK_F), VR, DP, CT);
                     else
                        declare
                           Field_Al : Natural;
                           St_Al    : Natural;
                           MVR      : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, DP, CT);
                        begin
                           if Field_Maps.Contains (Ctx.Fields, CK_F) then
                              Field_Al := Explicit_Field_Align (Field_Maps.Element (Ctx.Fields, CK_F), CTI.Align);
                           else
                              Field_Al := Max_Nat (1, CTI.Align);
                           end if;
                           St_Al := Max_Nat (1, Min_Nat (Max_Align, Field_Al));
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
                        if Field_Maps.Contains (Ctx.Fields, DK) and then Uses_Bitfield_Access (Ctx, Field_Maps.Element (Ctx.Fields, DK), CT) then
                           DV.Pir_Name    := To_Unbounded_String (Dst_Ptr);
                           DV.Is_Bitfield := True;
                           DV.BF_FE       := Field_Maps.Element (Ctx.Fields, DK);
                           DV.Align       := 1;
                        else
                           DV.Pir_Name := To_Unbounded_String (FP);
                           if Field_Maps.Contains (Ctx.Fields, DK) then
                              DV.Align := Explicit_Field_Align (Field_Maps.Element (Ctx.Fields, DK), CTI.Align);
                           else
                              DV.Align := CTI.Align;
                           end if;
                        end if;
                        Bind_Temp_Var (Ctx, Bound_Discs, DK, DV);
                     end;
                  end if;
               else
                  declare
                     Has_Exp_Off : constant Boolean :=
                       Field_Maps.Contains (Ctx.Fields, CID_K) and then Field_Maps.Element (Ctx.Fields, CID_K).Has_Explicit_Offset;
                     Comp_Al     : constant Natural :=
                       Max_Nat (1, Min_Nat (Max_Align, Natural (Sel_Int (Has_Exp_Off, 1, Integer (Max_Nat (1, CTI.Align))))));
                     Desc_Al     : constant Natural :=
                       Max_Nat (1, Min_Nat (Max_Align, Natural (Sel_Int (Has_Exp_Off, 1, 8))));
                  begin
                     Emit_Init_Nested_Comp (Ctx, FP, CT, CTI, C_Exp, Comp_Al => Comp_Al, Desc_Al => Desc_Al);
                  end;
               end if;
               Pop_Var_Saved_Overlay (Ctx, Ov);
            end;
            Idx := Idx + 1;
         end loop;
      end;
      Restore_Temp_Vars (Ctx, Bound_Discs);
   end Emit_Init_Record_Agg;

   procedure Emit_Init_Array_Agg
     (Ctx          : Context;
      Dst_Ptr      : String;
      Dst_Type     : TREE;
      DTI          : Type_Info;
      Init_Node    : TREE;
      Dst_Firsts   : Str_Array_4;
      Dst_Lasts    : Str_Array_4;
      Exact_Bounds : Boolean;
      Max_Align    : Natural)
   is
   begin
      -- P6-W5.1: Sliding named (or mixed named/positional/string) multi-D aggregate without `others`!
      -- Evaluate with base array type via Pass-1 so named choices slide cleanly onto Dst_Type bounds.
      if DTI.Kind = TK_Constrained_Array and then not Exact_Bounds
        and then Is_Named_No_Others_Agg (Init_Node, Max_Nat (1, Min_Nat (DTI.NDims, Max_Array_Dims)))
      then
         declare
            SV : constant Expr_Val := Emit_Expr (Ctx, Init_Node, Dst_Type);
         begin
            Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Dst_Type, DTI, SV, Exact_Bounds => False,
              Dst_Firsts => Dst_Firsts, Dst_Lasts => Dst_Lasts);
            Emit_Copy_Composite (Ctx, Dst_Ptr, SV, Dst_Type, Max_Align => Max_Align);
            return;
         end;
      end if;
      declare
         ETI    : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
         ND_Tot : constant Natural := Max_Nat (1, DTI.NDims);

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
                  Assocs   : SEQ_TYPE := LIST (D (AS_GENERAL_ASSOC_S, Agg_Node));
                  Item     : TREE;
                  Pos      : Integer_64 := 0;
                  Lo_Reg   : Unbounded_String;
                  Hi_Reg   : Unbounded_String;
                  Stride_U : Unbounded_String := Null_Unbounded_String;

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
                           Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & Img (Long_Integer (SLen_I)) & ", " & To_String (D2Len));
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

                  procedure Store_Elem_At (Off64 : String; Val_Node : TREE; Idx_Ty : String := "i64") is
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
                           Emit_Inst (Ctx.E, Scaled & " = mul.i64 " & Off64 & ", " & To_String (Stride_U));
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
                                 ESz : constant Natural := Elem_Storage_Size (Ctx, ETI);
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
                                 Emit_Inst (Ctx.E, Byt & " = mul.i64 " & To_String (Stride_U) & ", " & Img (ESz));
                                 Emit_Inst (Ctx.E, "memcpy " & To_String (EP_S) & ", " & To_String (SV.Reg) & ", " & Byt & ", align " & Img (Max_Nat (1, Min_Nat (Max_Nat (1,
                                    ETI.Align),
                                    Max_Align))));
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
                           EP2 : constant String := Emit_Elem_Ptr (Ctx, ETI, Cur_Ptr, Off64, Idx_Ty => Idx_Ty);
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
                                      ", " & EP2 & ", align " & Img (Max_Nat (1, Min_Nat (Max_Nat (1, ETI.Align), Max_Align))));
                                 end;
                              end;
                           else
                              Emit_Init_Nested_Comp (Ctx, EP2, DTI.Elem_Type, ETI, Val_Node,
                                Comp_Al           => Max_Nat (1, Min_Nat (Max_Align, Max_Nat (1, ETI.Align))),
                                Desc_Al           => Min_Nat (8, Max_Align),
                                Check_Base_Bounds => False);
                           end if;
                        end;
                     end if;
                  end Store_Elem_At;
               begin
                  if Dim < ND_Tot then
                     Stride_U := To_Unbounded_String (Compute_Sub_Stride (Dim));
                  end if;
                  Get_Dim_Lo_Hi (Dim, Lo_Reg, Hi_Reg);

                  -- First pass: handle any "others => val" along this dimension
                  -- Skip indices covered by explicit positional/named choices so `val` is evaluated ONLY for uncovered slots (LRM 4.3.2 / c43210a)
                  declare
                     type Static_Span is record
                        Lo, Hi : Integer_64 := 0;
                     end record;
                     package Span_Vecs is new A83_Vectors (Positive, Static_Span);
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
                                          Span_Vecs.Append (Spans, (Lo => Eval_Int64 (SV), Hi => Eval_Int64 (SV)));
                                       else
                                          Has_Dyn_Ch := True;
                                       end if;
                                    end;
                                 elsif KIND (Ch) = DN_CHOICE_RANGE then
                                    declare
                                       SLo, SHi : Integer_64 := 0;
                                       Found_SR : Boolean;
                                    begin
                                       Try_Get_Static_Discrete_Range (Ctx, D (AS_DISCRETE_RANGE, Ch), SLo, SHi, Found_SR);
                                       if Found_SR then
                                          Span_Vecs.Append (Spans, (Lo => SLo, Hi => SHi));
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
                           Emit_Inst (Ctx.E, Ovf & " = cmp_gt_s.i64 " & Img (Long_Integer (Pos_Cnt)) & ", " & DLen);
                           Emit_Check_Fail_If (Ctx, Ovf);
                        end;
                     end if;
                     if not Is_Void_Tree (Others_Exp) then
                        declare
                           Skip_Zero_Bit_Loop : Boolean := False;
                        begin
                           if DTI.Is_Bit_Packed and then not Check_Only and then Dim = ND_Tot
                             and then Pos_Cnt = 0 and then Span_Vecs.Is_Empty (Spans) and then not Has_Dyn_Ch
                           then
                              declare
                                 OE : TREE := Others_Exp;
                                 SV : TREE;
                              begin
                                 while not Is_Void_Tree (OE) and then KIND (OE) = DN_PARENTHESIZED loop
                                    OE := D (AS_EXP, OE);
                                 end loop;
                                 if not Is_Void_Tree (OE)
                                   and then (KIND (OE) = DN_USED_OBJECT_ID or else KIND (OE) = DN_USED_CHAR
                                             or else KIND (OE) = DN_NUMERIC_LITERAL)
                                 then
                                    SV := Safe_SM_Value (OE);
                                    if Has_Static_Val (SV) and then Eval_Int64 (SV) = 0 then
                                       if not Ctx.Enable_Checks or else Is_Void_Tree (DTI.Elem_Type) then
                                          Skip_Zero_Bit_Loop := True;
                                       else
                                          declare
                                             CS     : Boolean;
                                             CF, CL : Integer_64;
                                          begin
                                             Get_Discrete_Bounds_Ctx (Ctx, DTI.Elem_Type, CS, CF, CL);
                                             if CS and then CF <= 0 and then CL >= 0 then
                                                Skip_Zero_Bit_Loop := True;
                                             end if;
                                          end;
                                       end if;
                                    end if;
                                 end if;
                              end;
                           end if;
                        if Skip_Zero_Bit_Loop then
                           null; -- Buffer already zero-initialized before Emit_Init_Array_Dim!
                        elsif Check_Only then
                           Check_Subagg_Bounds (Others_Exp);
                        elsif Target_Ptr_Bytes (Ctx) <= 4
                          and then Dim = ND_Tot
                          and then not DTI.Is_Bit_Packed
                          and then Span_Vecs.Is_Empty (Spans)
                          and then not Has_Dyn_Ch
                          and then DTI.Kind = TK_Constrained_Array
                          and then not DTI.Is_Dynamic
                          and then Length (Dst_Firsts (Dim)) = 0
                          and then Dim <= DTI.NDims
                          and then DTI.Dims (Dim).Is_Static
                          and then DTI.Dims (Dim).First >= -1_000_000_000
                          and then DTI.Dims (Dim).Last <= 1_000_000_000
                        then
                           declare
                              Dim_Len : Integer_64 := 0;
                              L_Hdr   : constant String := Next_Label (Ctx.E, "agg_hdr");
                              L_Body  : constant String := Next_Label (Ctx.E, "agg_bdy");
                              L_Done  : constant String := Next_Label (Ctx.E, "agg_end");
                              I_Reg   : constant String := Next_Reg (Ctx.E, "ai");
                              Cond    : constant String := Next_Reg (Ctx.E, "ac");
                              Next_I  : constant String := Next_Reg (Ctx.E, "ain");
                              Start32 : constant String :=
                                Sel_Str (Pos_Cnt > 0, Img (Long_Integer (Pos_Cnt)), "0");
                           begin
                              if DTI.Dims (Dim).Last >= DTI.Dims (Dim).First then
                                 Dim_Len := DTI.Dims (Dim).Last - DTI.Dims (Dim).First + 1;
                              end if;
                              Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Start32 & ")");
                              Emit_Label (Ctx.E, L_Hdr, I_Reg & ": i32");
                              Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i32 " & I_Reg & ", " & Img (Long_Integer (Dim_Len)));
                              Emit_Term (Ctx.E, "br " & Cond & ", " & L_Body & ", " & L_Done);
                              Emit_Label (Ctx.E, L_Body);
                              Store_Elem_At (I_Reg, Others_Exp, Idx_Ty => "i32");
                              Emit_Inst (Ctx.E, Next_I & " = add.i32 " & I_Reg & ", 1 [unsafe_s]");
                              Emit_Term (Ctx.E, "jmp " & L_Hdr & "(" & Next_I & ")");
                              Emit_Label (Ctx.E, L_Done);
                           end;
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
                             Sel_Str (Pos_Cnt > 0 and then Span_Vecs.Is_Empty (Spans) and then not Has_Dyn_Ch,
                               Img (Long_Integer (Pos_Cnt)), "0");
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
                           if not Span_Vecs.Is_Empty (Spans) and then not Has_Dyn_Ch then
                              -- Compute actual Ada index Idx64 = Lo_Reg + I_Reg and skip if covered by any static span
                              declare
                                 Idx64 : constant String := Next_Reg (Ctx.E, "oidx");
                                 Cov   : Unbounded_String;
                                 L_Do  : constant String := Next_Label (Ctx.E, "agg_do");
                              begin
                                 Emit_Inst (Ctx.E, Idx64 & " = add.i64 " & To_String (Lo_Reg) & ", " & I_Reg);
                                 for S_I in Span_Vecs.First_Index (Spans) .. Span_Vecs.Last_Index (Spans) loop
                                    declare
                                       C1  : constant String := Next_Reg (Ctx.E, "oc1");
                                       C2  : constant String := Next_Reg (Ctx.E, "oc2");
                                       InS : constant String := Next_Reg (Ctx.E, "oin");
                                       Sp  : constant Static_Span := Span_Vecs.Element (Spans, S_I);
                                    begin
                                       Emit_Inst (Ctx.E, C1 & " = cmp_ge_s.i64 " & Idx64 & ", " & Img (Long_Integer (Sp.Lo)));
                                       Emit_Inst (Ctx.E, C2 & " = cmp_le_s.i64 " & Idx64 & ", " & Img (Long_Integer (Sp.Hi)));
                                       Emit_Inst (Ctx.E, InS & " = and.i8 " & C1 & ", " & C2);
                                       if S_I = Span_Vecs.First_Index (Spans) then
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
                        end;
                     end if;
                     -- Check positional element count against dimension length when no OTHERS (c48009e, c48009f)
                     if Ctx.Enable_Checks and then Is_Void_Tree (Others_Exp)
                       and then Pos_Cnt > 0 and then Span_Vecs.Is_Empty (Spans) and then not Has_Dyn_Ch
                     then
                        declare
                           DLen : constant String := Emit_Dim_Len_I64 (Ctx, To_String (Lo_Reg), To_String (Hi_Reg));
                           Mis  : constant String := Next_Reg (Ctx.E, "apmis");
                        begin
                           Emit_Inst (Ctx.E, Mis & " = cmp_ne.i64 " & DLen & ", " & Img (Long_Integer (Pos_Cnt)));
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
                                    if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, ChK) then
                                       declare
                                          SR : constant Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, ChK);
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
                        Store_Elem_At (Img (Long_Integer (Pos)), Item);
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
                     PW_B : constant Natural := Small_Packed_Word_Bytes (Ctx, DTI);
                  begin
                     if PW_B > 0 and then Length (Dst_Firsts (1)) = 0 then
                        declare
                           WT   : constant String :=
                             Sel_Str (PW_B = 1, "i8",
                               Sel_Str (PW_B = 2, "i16",
                                 Sel_Str (PW_B = 4, "i32", "i64")));
                           D_Al : constant Natural := Min_Nat (Target_Scalar_Align (Ctx, PW_B), Max_Nat (1, Min_Nat (Max_Nat (1, DTI.Align), Max_Align)));
                        begin
                           Emit_Inst (Ctx.E, "store." & WT & " 0, " & Dst_Ptr & ", align " & Img (D_Al));
                        end;
                     else
                        declare
                           Fs_Z, Ls_Z   : Str_Array_4;
                           Tot_Z, Byt_Z : Unbounded_String;
                        begin
                           for D_I in 1 .. ND_Tot loop
                              Get_Dim_Lo_Hi (D_I, Fs_Z (D_I), Ls_Z (D_I));
                           end loop;
                           Emit_Array_Byte_Size_I64 (Ctx, Fs_Z, Ls_Z, ND_Tot, 1, Tot_Z, Byt_Z, Is_Bit_Packed => True);
                           Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & To_String (Byt_Z) & ", align 1");
                        end;
                     end if;
                  end;
               end if;
               Emit_Init_Array_Dim (Dst_Ptr, Init_Node, 1);
      end;
   end Emit_Init_Array_Agg;

   procedure Emit_Init_Composite
     (Ctx          : Context;
      Dst_Ptr      : String;
      Dst_Type     : TREE;
      Init_Node    : TREE;
      Dst_Firsts   : Str_Array_4 := (others => Null_Unbounded_String);
      Dst_Lasts    : Str_Array_4 := (others => Null_Unbounded_String);
      Exact_Bounds : Boolean := False;
      Max_Align    : Natural := 8;
      No_Alias     : Boolean := False)
   is
      DTI : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
   begin
      if Is_Void_Tree (Init_Node) then
         return;
      end if;
      if KIND (Init_Node) = DN_QUALIFIED then
         declare
            Qual_T : constant TREE := Subst_Tree (Ctx, D (SM_EXP_TYPE, Init_Node));
            QTI    : Type_Info := DTI;
         begin
            if not Is_Void_Tree (Qual_T) then
               QTI := Get_Type_Info (Ctx, Qual_T);
            end if;
            if not Is_Void_Tree (Qual_T)
              and then (QTI.Kind = TK_Constrained_Array or else QTI.Kind = TK_Unconstrained_Array)
              and then (DTI.Kind = TK_Constrained_Array or else DTI.Kind = TK_Unconstrained_Array)
            then
               -- P3-3.6 / P5-R4: Evaluate qualified array with Qual_T first (enforcing Qual_T's exact bounds),
               -- then check/slide into Dst_Type!
               declare
                  Src : constant Expr_Val := Emit_Expr (Ctx, Init_Node, Qual_T);
               begin
                  Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Dst_Type, DTI, Src, Exact_Bounds => Exact_Bounds,
                    Dst_Firsts => Dst_Firsts, Dst_Lasts => Dst_Lasts);
                  Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align => Max_Align, No_Alias => No_Alias);
               end;
            else
               Emit_Init_Composite (Ctx, Dst_Ptr, Dst_Type, D (AS_EXP, Init_Node), Dst_Firsts, Dst_Lasts, Exact_Bounds => True, Max_Align => Max_Align, No_Alias => No_Alias);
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
           and then (KIND (D (AS_EXP, Init_Node)) = DN_AGGREGATE or else KIND (D (AS_EXP, Init_Node)) = DN_STRING_LITERAL)
         then
            -- LRM 4.3.2(5)+(9) (c43205f): parenthesized aggregate loses applicable index constraint
            -- (lower bound comes from base index subtype 'FIRST), and as an aggregate component must match Dst_Type bounds!
            declare
               Base_Arr : constant TREE := Subst_Base_Type (Ctx, Dst_Type);
               Src      : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP, Init_Node), Base_Arr);
            begin
               Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Dst_Type, DTI, Src, Exact_Bounds => Exact_Bounds,
                 Dst_Firsts => Dst_Firsts, Dst_Lasts => Dst_Lasts);
               Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align => Max_Align, No_Alias => No_Alias);
            end;
            return;
         end if;
         Emit_Init_Composite (Ctx, Dst_Ptr, Dst_Type, D (AS_EXP, Init_Node), Dst_Firsts, Dst_Lasts, Exact_Bounds => Exact_Bounds, Max_Align => Max_Align, No_Alias => No_Alias);
         return;
      end if;

      if KIND (Init_Node) = DN_AGGREGATE then
         if DTI.Kind = TK_Record then
            Emit_Init_Record_Agg (Ctx, Dst_Ptr, Dst_Type, DTI, Init_Node, Max_Align);
         elsif (DTI.Kind = TK_Constrained_Array or else DTI.Kind = TK_Unconstrained_Array) then
            Emit_Init_Array_Agg (Ctx, Dst_Ptr, Dst_Type, DTI, Init_Node, Dst_Firsts, Dst_Lasts, Exact_Bounds, Max_Align);
         end if;
         return;
      end if;

      -- General composite expression copy
      declare
         Src : Expr_Val;
      begin
         if No_Alias then
            Src := Emit_Expr_Into (Ctx, Init_Node, Dst_Type, Dst_Ptr, Dest_Align => Min_Nat (DTI.Align, Max_Align));
            if To_String (Src.Reg) = Dst_Ptr then
               return;
            end if;
         else
            Src := Emit_Expr (Ctx, Init_Node, Dst_Type);
         end if;
         if DTI.Kind = TK_Constrained_Array then
            Cg_Expr_Arrays.Emit_Constrained_Array_Check (Ctx, Dst_Type, DTI, Src, Exact_Bounds => Exact_Bounds,
              Dst_Firsts => Dst_Firsts, Dst_Lasts => Dst_Lasts);
         end if;
         Emit_Copy_Composite (Ctx, Dst_Ptr, Src, Dst_Type, Max_Align => Max_Align, No_Alias => No_Alias);
      end;
   end Emit_Init_Composite;

   -- P3-6.2 / P4: Resolve the most-derived DN_ENUMERATION carrying custom SM_REP codes
   -- (walking SM_BASE_TYPE without jumping over derived types' own overriding rep clauses,
   -- then walking SM_DERIVED only when no explicit SM_REP exists on the derived type).
   function Find_Enum_Rep_Type (Ctx : Context; T : TREE) return TREE is
   begin
      return Query_Enum_Rep (Base_Of_Type (Ctx, T)).Rep_Type;
   end Find_Enum_Rep_Type;

   function Enum_Rep_Has_Negative (BT : TREE) return Boolean is
   begin
      return Query_Enum_Rep (BT).Has_Neg;
   end Enum_Rep_Has_Negative;

   procedure Emit_Enum_Rep_Table
     (Ctx     : Context;
      BT      : TREE;
      Sym_Out : out Unbounded_String;
      Count   : out Natural)
   is
      Sym : constant String := "@ada_erep_" & Tree_Key_Str (BT);
      EL  : SEQ_TYPE := LIST (D (SM_LITERAL_S, BT));
      Lit : TREE;
      Buf : Unbounded_String := To_Unbounded_String (".rodata " & Sym & ", align " & Al_I64 (Ctx) & ASCII.LF);
      N   : Natural := 0;
   begin
      while not IS_EMPTY (EL) loop
         POP (EL, Lit);
         declare
            RV : constant TREE := D (SM_REP, Lit);
            IV : Integer_64;
         begin
            if Has_Static_Val (RV) then
               IV := Eval_Int64 (RV);
            else
               IV := Integer_64 (DI (SM_POS, Lit));
            end if;
            Append (Buf, "    .i64 " & Img (Long_Integer (IV)) & ASCII.LF);
            N := N + 1;
         end;
      end loop;
      if N = 0 then
         Append (Buf, "    .zero 8" & ASCII.LF);
      end if;
      Append (Buf, ".enddata");
      Count := N;
      Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
      Sym_Out := To_Unbounded_String (Sym);
   end Emit_Enum_Rep_Table;

   function Emit_Enum_Pos_To_Rep_I64
     (Ctx    : Context;
      BT     : TREE;
      Val_R  : String;
      Pir_Ty : String) return String
   is
      Cnt : Natural := 0;
      Tbl : Unbounded_String;
      P64 : constant String := Emit_Int_Convert (Ctx, Val_R, Pir_Ty, "i64", Is_Unsigned => True);
      TA  : constant String := Next_Reg (Ctx.E, "erpt");
      Off : constant String := Next_Reg (Ctx.E, "erpo");
      EP  : constant String := Next_Reg (Ctx.E, "erpp");
      RV  : constant String := Next_Reg (Ctx.E, "erpv");
   begin
      Emit_Enum_Rep_Table (Ctx, BT, Tbl, Cnt);
      pragma Unreferenced (Cnt);
      Emit_Inst (Ctx.E, TA & " = addr " & To_String (Tbl));
      Emit_Inst (Ctx.E, Off & " = mul.i64 " & P64 & ", 8 [unsafe_s]");
      Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & TA & ", " & Off & " [inbounds]");
      Emit_Inst (Ctx.E, RV & " = load.i64 " & EP & ", align " & Al_I64 (Ctx));
      return RV;
   end Emit_Enum_Pos_To_Rep_I64;

   function Emit_Enum_Rep_I64_To_Pos
     (Ctx     : Context;
      BT      : TREE;
      Rep_I64 : String) return String
   is
      Cnt  : Natural := 0;
      Tbl  : Unbounded_String;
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
      Emit_Enum_Rep_Table (Ctx, BT, Tbl, Cnt);
      Emit_Inst (Ctx.E, TA & " = addr " & To_String (Tbl));
      Emit_Term (Ctx.E, "jmp " & L_H & "(0)");
      Emit_Label (Ctx.E, L_H, IR & ": i64");
      Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & IR & ", " & Img (Cnt));
      Emit_Term (Ctx.E, "br " & Cnd & ", " & L_B & ", " & L_D & "(0)");
      Emit_Label (Ctx.E, L_B);
      Emit_Inst (Ctx.E, Off & " = mul.i64 " & IR & ", 8 [unsafe_s]");
      Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & TA & ", " & Off & " [inbounds]");
      Emit_Inst (Ctx.E, CV & " = load.i64 " & EP & ", align " & Al_I64 (Ctx));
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
     (Ctx       : Context;
      Rec_Ptr   : String;
      Rec_T     : TREE;
      Field_Def : TREE;
      Use_CK    : Unsigned_32)
   is
      Base_R     : constant TREE := Subst_Base_Type (Ctx, Rec_T);
      RTI        : constant Type_Info := Get_Type_Info (Ctx, Base_R);
      Target_Def : constant TREE := Canonical_Def (Field_Def);

      function Comp_List_Contains (CL : TREE) return Boolean is
         Found : Boolean := False;

         procedure Check_Comp (ID : TREE; Var_Decl : TREE) is
            pragma Unreferenced (Var_Decl);
         begin
            if not Found and then (Canonical_Def (ID) = Target_Def or else Tree_Key (ID) = Use_CK) then
               Found := True;
            end if;
         end Check_Comp;
         procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp_Id => Check_Comp);
      begin
         if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then return False; end if;
         Walk_Comps (CL);
         if Found then
            return True;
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
            if not Field_Maps.Contains (Ctx.Fields, DK) then return; end if;
            declare
               DFE   : constant Field_Entry := Field_Maps.Element (Ctx.Fields, DK);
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
                           OC       : Unbounded_String;
                        begin
                           Emit_Variant_Choice_Match (Ctx, DV64, DT_A, D (AS_CHOICE_S, VN2), Dummy_Ot, OC);
                           pragma Unreferenced (Dummy_Ot);
                           if Length (OC) > 0 then
                              if Length (Other_Cond) = 0 then
                                 Other_Cond := OC;
                              else
                                 declare
                                    O2 : constant String := Next_Reg (Ctx.E, "vcoo");
                                 begin
                                    Emit_Inst (Ctx.E, O2 & " = or.i8 " & To_String (Other_Cond) & ", " & To_String (OC));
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
                        MC       : Unbounded_String;
                     begin
                        Emit_Variant_Choice_Match (Ctx, DV64, DT_A, D (AS_CHOICE_S, Matched_V), Dummy_Ot, MC);
                        pragma Unreferenced (Dummy_Ot);
                        if Length (MC) > 0 then
                           declare
                              Bad : constant String := Next_Reg (Ctx.E, "vcbd");
                           begin
                              Emit_Inst (Ctx.E, Bad & " = xor.i8 " & To_String (MC) & ", 1");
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
     (Ctx       : Context;
      Rec_Ptr   : String;
      FE        : Field_Entry;
      Comp_Type : TREE) return String
   is
      TI          : constant Type_Info := Get_Type_Info (Ctx, Comp_Type);
      Eff_Bits    : constant Natural := Min_Nat (FE.Bit_Size, 64);
      Total_Bytes : constant Natural := (FE.Bit_Offset + Eff_Bits + 7) / 8;
      Low_Bytes   : constant Natural := Min_Nat (8, Total_Bytes);
      Acc         : Unbounded_String;
      Sh_R        : Unbounded_String;
   begin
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
      return Cg_Expr_Scalar.Emit_I64_To_Scalar_Bits (Ctx, To_String (Sh_R), Comp_Type, TI, Bit_Width => Eff_Bits);
   end Emit_Bitfield_Load;

   procedure Emit_Bitfield_Store
     (Ctx          : Context;
      Rec_Ptr      : String;
      FE           : Field_Entry;
      Val_Reg      : String;
      Val_Pir_Type : String;
      Comp_Type    : TREE)
   is
      CTI         : constant Type_Info := Get_Type_Info (Ctx, Comp_Type);
      Eff_Bits    : constant Natural := Min_Nat (FE.Bit_Size, 64);
      Total_Bytes : constant Natural := (FE.Bit_Offset + Eff_Bits + 7) / 8;
      Full_Bytes  : constant Natural := (FE.Bit_Offset + FE.Bit_Size + 7) / 8;
      N_Bytes     : constant Natural := Min_Nat (8, Total_Bytes);
      Val_EV      : Expr_Val;
      V64         : Unbounded_String;
      Shifted     : Unbounded_String;

      procedure Emit_Store_Masked_Byte
        (Byte_Off  : Natural;
         Byte_Val  : String;
         Byte_Mask : Natural;
         Pfx       : String)
      is
         Off_R : constant String := Next_Reg (Ctx.E, Pfx & "o");
         BP    : constant String := Next_Reg (Ctx.E, Pfx & "p");
      begin
         Emit_Inst (Ctx.E, Off_R & " = const.i64 " & Img (Byte_Off));
         Emit_Inst (Ctx.E, BP & " = ptr_add.i64 " & Rec_Ptr & ", " & Off_R & " [inbounds]");
         if Byte_Mask = 255 then
            Emit_Inst (Ctx.E, "store.i8 " & Byte_Val & ", " & BP & ", align 1");
         else
            declare
               Old_B : constant String := Next_Reg (Ctx.E, Pfx & "ol");
               Clr_M : constant Natural := 255 - Byte_Mask;
               Cl_B  : constant String := Next_Reg (Ctx.E, Pfx & "cl");
               An_B  : constant String := Next_Reg (Ctx.E, Pfx & "an");
               New_B : constant String := Next_Reg (Ctx.E, Pfx & "nw");
            begin
               Emit_Inst (Ctx.E, Old_B & " = load.i8 " & BP & ", align 1");
               Emit_Inst (Ctx.E, Cl_B & " = and.i8 " & Old_B & ", " & Img (Clr_M));
               Emit_Inst (Ctx.E, An_B & " = and.i8 " & Byte_Val & ", " & Img (Byte_Mask));
               Emit_Inst (Ctx.E, New_B & " = or.i8 " & Cl_B & ", " & An_B);
               Emit_Inst (Ctx.E, "store.i8 " & New_B & ", " & BP & ", align 1");
            end;
         end if;
      end Emit_Store_Masked_Byte;
   begin
      Val_EV.Kind     := EK_Scalar;
      Val_EV.Reg      := To_Unbounded_String (Val_Reg);
      Val_EV.Pir_Type := To_Unbounded_String (Val_Pir_Type);
      Val_EV.Ada_Type := Comp_Type;
      V64 := To_Unbounded_String (Cg_Expr_Scalar.Emit_Scalar_Bits_To_I64 (Ctx, Val_EV, Comp_Type, CTI));
      if FE.Bit_Size < 64 then
         declare
            M_Val : constant Unsigned_64 := Shift_Left (U64_One, FE.Bit_Size) - U64_One;
            MR    : constant String := Next_Reg (Ctx.E, "bsm");
            AR    : constant String := Next_Reg (Ctx.E, "bsa");
         begin
            Emit_Inst (Ctx.E, MR & " = const.i64 " & Img (Long_Integer (To_I64 (M_Val))));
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
            Lo_In_Byte : constant Natural := Natural (Sel_Int (K = 0, Integer (FE.Bit_Offset), 0));
            End_Tot    : constant Natural := FE.Bit_Offset + FE.Bit_Size;
            Hi_In_Byte : constant Natural := Min_Nat (8, End_Tot - K * 8);
            Bits_Here  : constant Natural := Hi_In_Byte - Lo_In_Byte;
            Byte_Mask  : constant Natural := Natural (U32_Shl (U32_Shl (1, Bits_Here) - 1, Lo_In_Byte));
            Byte_Val   : Unbounded_String;
         begin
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
            Emit_Store_Masked_Byte (FE.Byte_Offset + K, To_String (Byte_Val), Byte_Mask, "bs");
         end;
      end loop;
      -- Handle 9th byte when Bit_Offset + Eff_Bits > 64 (e.g., 64-bit bitfield at non-zero bit offset!)
      if Total_Bytes > 8 and then FE.Bit_Offset > 0 then
         declare
            Bits_9    : constant Natural := (FE.Bit_Offset + Eff_Bits) - 64;
            Byte_Mask : constant Natural := Natural (U32_Shl (1, Bits_9) - 1);
            RSh9      : constant String := Next_Reg (Ctx.E, "bsr9");
            Tr9       : constant String := Next_Reg (Ctx.E, "bst9");
         begin
            Emit_Inst (Ctx.E, RSh9 & " = shr.i64 " & To_String (V64) & ", " & Img (64 - FE.Bit_Offset));
            Emit_Inst (Ctx.E, Tr9 & " = trunc.i8 " & RSh9);
            Emit_Store_Masked_Byte (FE.Byte_Offset + 8, Tr9, Byte_Mask, "bs9");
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
                  Lo_B   : Natural := 0;
                  Hi_B   : constant Natural := Min_Nat (8, End_Bit - K * 8);
                  Bits_H : Natural;
                  BMask  : Natural;
               begin
                  if K * 8 < Start_Bit then
                     Lo_B := Start_Bit - K * 8;
                  end if;
                  Bits_H := Hi_B - Lo_B;
                  BMask  := Natural (U32_Shl (U32_Shl (1, Bits_H) - 1, Lo_B));
                  Emit_Store_Masked_Byte (FE.Byte_Offset + K, To_String (Fill_Byte), BMask, "bsw");
               end;
            end loop;
         end;
      end if;
   end Emit_Bitfield_Store;

   -- P3-6.7: Field-by-field change-of-representation copy between two record buffers (LRM 13.6)
   function Emit_Field_Addr
     (Ctx     : Context;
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
     (Ctx       : Context;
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
         Al : constant Natural := Max_Nat (1, Min_Nat (Max_Align, Explicit_Field_Align (FE, Comp_TI.Align)));
      begin
         Emit_Inst (Ctx.E, FV & " = load." & To_String (Comp_TI.Pir_Type) & " " & FP & ", align " & Img (Al));
         return Emit_Mem_Decode_Scalar (Ctx, FV, To_String (Comp_TI.Pir_Type), Comp_Type);
      end;
   end Emit_Load_Field_Scalar;

   procedure Emit_Store_Field_Scalar
     (Ctx       : Context;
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
            Al  : constant Natural := Max_Nat (1, Min_Nat (Max_Align, Explicit_Field_Align (FE, Comp_TI.Align)));
            MVR : constant String := Emit_Mem_Encode_Scalar (Ctx, Val_Reg, To_String (Comp_TI.Pir_Type), Comp_Type);
         begin
            Emit_Inst (Ctx.E, "store." & To_String (Comp_TI.Pir_Type) & " " & MVR & ", " & FP & ", align " & Img (Al));
         end;
      end if;
   end Emit_Store_Field_Scalar;

   function Emit_Load_Field_I64
     (Ctx       : Context;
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

   procedure Emit_Variant_Choice_Match
     (Ctx       : Context;
      DV64      : String;
      Disc_Type : TREE;
      Choice_S  : TREE;
      Is_Others : out Boolean;
      Cond_Reg  : out Unbounded_String)
   is
      CS  : SEQ_TYPE := LIST (Choice_S);
      Ch  : TREE;
      Hit : Unbounded_String := Null_Unbounded_String;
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
      Cond_Reg := Hit;
   end Emit_Variant_Choice_Match;

   procedure Emit_Record_Rep_Copy_Into
     (Ctx        : Context;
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
         R : TREE;

         function Search_DS (DS : TREE) return TREE is
            DL : SEQ_TYPE;
            DD : TREE;
         begin
            if Is_Void_Tree (DS) then return CONST_VOID; end if;
            DL := LIST (DS);
            while not IS_EMPTY (DL) loop
               POP (DL, DD);
               if (KIND (DD) = DN_DSCRMT_DECL or else KIND (DD) = DN_VARIABLE_DECL) then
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
            Res_T : TREE;
            VP    : TREE;
         begin
            if Is_Void_Tree (CL) or else KIND (CL) /= DN_COMP_LIST then return CONST_VOID; end if;
            Res_T := Search_DS (D (AS_DECL_S, CL));
            if not Is_Void_Tree (Res_T) then return Res_T; end if;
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
                        Res_T := Search_CL (D (AS_COMP_LIST, VN));
                        if not Is_Void_Tree (Res_T) then return Res_T; end if;
                     end if;
                  end loop;
               end;
            end if;
            return CONST_VOID;
         end Search_CL;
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
         if Is_Void_Tree (Src_CID) or else not Field_Maps.Contains (Ctx.Fields, DK) then return; end if;
         SK := Tree_Key (Src_CID);
         if not Field_Maps.Contains (Ctx.Fields, SK) then return; end if;
         declare
            SFE     : constant Field_Entry := Field_Maps.Element (Ctx.Fields, SK);
            DFE     : constant Field_Entry := Field_Maps.Element (Ctx.Fields, DK);
            SCT     : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Src_CID));
            SCTI    : constant Type_Info := Get_Type_Info (Ctx, SCT);
            DCT     : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Can_D));
            DCTI    : constant Type_Info := Get_Type_Info (Ctx, DCT);
            Comp_Al : constant Natural := Max_Nat (1, Min_Nat (Max_Align, Natural (Sel_Int (DFE.Has_Explicit_Offset, 1, Integer (Max_Nat (1, DCTI.Align))))));
            Desc_Al : constant Natural := Max_Nat (1, Min_Nat (Max_Align, Natural (Sel_Int (DFE.Has_Explicit_Offset, 1, 8))));
            Src_DAl : constant Natural := Max_Nat (1, Min_Nat (Max_Align, Natural (Sel_Int (SFE.Has_Explicit_Offset, 1, 8))));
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
                        SV     : Expr_Val;
                        ND_S   : constant Natural := Max_Nat (1, Min_Nat (SCTI.NDims, Max_Array_Dims));
                        ND_D   : constant Natural := Max_Nat (1, Min_Nat (DCTI.NDims, Max_Array_Dims));
                     begin
                        Emit_Unpack_Arr_Desc (Ctx, SP, SCT, SV, Desc_Ty => Get_Arr_Desc_Type (Ctx, ND_S), Align => Src_DAl);
                        declare
                           ETI_D : constant Type_Info := Get_Type_Info (Ctx, DCTI.Elem_Type);
                           EAl_D : constant Natural := Elem_Storage_Align (Ctx, ETI_D);
                           ESz_D : constant Natural := Elem_Storage_Size (Ctx, ETI_D);
                           T_D, B_D : Unbounded_String;
                           NP_D     : Unbounded_String;
                        begin
                           Emit_Array_Byte_Size_I64 (Ctx, SV.First_Regs, SV.Last_Regs, ND_D, ESz_D, T_D, B_D, Is_Bit_Packed => DCTI.Is_Bit_Packed);
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (B_D), EAl_D, "rc"), "ptr", NP_D);
                           if not Discs_Only then
                              Emit_Copy_Composite (Ctx, To_String (NP_D), SV, DCT);
                           end if;
                           Emit_Store_Arr_Desc (Ctx, DP, To_String (NP_D), SV.First_Regs, SV.Last_Regs, ND_D,
                             Desc_Ty => Get_Arr_Desc_Type (Ctx, ND_D), Align => Desc_Al);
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
                           St_Ok : Boolean;
                        begin
                           Cg_Expr_Arrays.Static_Array_Total_Elems (DATI, Tot, St_Ok);
                           if not St_Ok or else Tot <= 0 then
                              return;
                           end if;
                           if DETI.Kind /= TK_Record
                             and then not Type_Has_Dyn_Arr (Ctx, DATI.Elem_Type)
                             and then not (DETI.Kind = TK_Constrained_Array and then not DETI.Is_Dynamic)
                           then
                              return;
                           end if;
                           declare
                              SE_Sz : constant Natural := Elem_Storage_Size (Ctx, SETI);
                              DE_Sz : constant Natural := Elem_Storage_Size (Ctx, DETI);

                              procedure On_El (C : Context; IR : String) is
                                 S_Off : constant String := Next_Reg (C.E, "rcso");
                                 D_Off : constant String := Next_Reg (C.E, "rcdo");
                                 S_EP  : constant String := Next_Reg (C.E, "rcse");
                                 D_EP  : constant String := Next_Reg (C.E, "rcde");
                              begin
                                 Emit_Inst (C.E, S_Off & " = mul.i64 " & IR & ", " & Img (SE_Sz));
                                 Emit_Inst (C.E, D_Off & " = mul.i64 " & IR & ", " & Img (DE_Sz));
                                 Emit_Inst (C.E, S_EP & " = ptr_add.i64 " & S_Arr_Ptr & ", " & S_Off & " [inbounds]");
                                 Emit_Inst (C.E, D_EP & " = ptr_add.i64 " & D_Arr_Ptr & ", " & D_Off & " [inbounds]");
                                 if DETI.Kind = TK_Record and then SETI.Kind = TK_Record then
                                    Emit_Record_Rep_Copy_Into (C, D_EP, DATI.Elem_Type, S_EP, SATI.Elem_Type, Discs_Only => True, Max_Align => Arr_Al);
                                 elsif DETI.Kind = TK_Constrained_Array and then DETI.Is_Dynamic then
                                    declare
                                       SV2 : Expr_Val;
                                       ET2 : constant Type_Info := Get_Type_Info (C, DETI.Elem_Type);
                                       T2, B2, NP2 : Unbounded_String;
                                       ND2  : constant Natural := Max_Nat (1, Min_Nat (DETI.NDims, Max_Array_Dims));
                                       NDS2 : constant Natural := Max_Nat (1, Min_Nat (SETI.NDims, Max_Array_Dims));
                                    begin
                                       Emit_Unpack_Arr_Desc (C, S_EP, SATI.Elem_Type, SV2,
                                         Desc_Ty => Get_Arr_Desc_Type (C, NDS2), Align => Src_DAl);
                                       Emit_Array_Byte_Size_I64 (C, SV2.First_Regs, SV2.Last_Regs, ND2, Elem_Storage_Size (C, ET2), T2, B2, Is_Bit_Packed => DETI.Is_Bit_Packed);
                                       Emit_Call_Or_Invoke (C, "@__ada_alloc",
                                         Emit_Clamp_Alloc_Size_I64 (C, To_String (B2), Elem_Storage_Align (C, ET2), "rc2"), "ptr", NP2);
                                       Emit_Store_Arr_Desc (C, D_EP, To_String (NP2), SV2.First_Regs, SV2.Last_Regs, ND2,
                                         Desc_Ty => Get_Arr_Desc_Type (C, ND2), Align => Desc_Al);
                                    end;
                                 elsif DETI.Kind = TK_Constrained_Array and then not DETI.Is_Dynamic
                                   and then SETI.Kind = TK_Constrained_Array and then not SETI.Is_Dynamic
                                 then
                                    Copy_Static_Arr_Discs (D_EP, S_EP, DATI.Elem_Type, SATI.Elem_Type, Arr_Al);
                                 end if;
                              end On_El;
                              procedure Run_Loop is new Emit_Counted_I64_Loop (On_Iter => On_El);
                           begin
                              Run_Loop (Ctx, Img (Long_Integer (Tot)), "rca");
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
            if (KIND (DD) = DN_DSCRMT_DECL or else KIND (DD) = DN_VARIABLE_DECL) then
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
               D_Name : constant TREE := D (AS_NAME, VP);
               D_Def  : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D_Name)));
               Src_D  : constant TREE := Find_Comp (Src_BR, Sym_Name (D_Def));
               SD_K   : Unsigned_32 := 0;
            begin
               if not Is_Void_Tree (Src_D) then
                  SD_K := Tree_Key (Src_D);
               end if;
               if SD_K /= 0 and then Field_Maps.Contains (Ctx.Fields, SD_K) then
                  declare
                     SFE  : constant Field_Entry := Field_Maps.Element (Ctx.Fields, SD_K);
                     DT_A : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Src_D));
                     DTI  : constant Type_Info := Get_Type_Info (Ctx, DT_A);
                     DV64 : constant String := Emit_Load_Field_I64 (Ctx, Src_Ptr, To_String (STI_R.Pir_Type), SFE, DT_A, DTI, Max_Align => Max_Align);
                     procedure Handle_Var (C : Context; VCL : TREE) is
                        pragma Unreferenced (C);
                     begin
                        Copy_CL (VCL);
                     end Handle_Var;
                     procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                  begin
                     Dispatch_V (Ctx, VP, DV64, DT_A, "rcv");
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
         Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI_R.Byte_Size) & ", align " & Img (Max_Nat (1, Min_Nat (Max_Nat (1, DTI_R.Align), Max_Align))));
      end if;
      Copy_DS (D (SM_DISCRIMINANT_S, Dst_BR), Is_Disc => True);
      Copy_CL (D (SM_COMP_LIST, Dst_BR));
   end Emit_Record_Rep_Copy_Into;

   procedure Emit_Default_Init
     (Ctx                 : Context;
      Dst_Ptr             : String;
      Dst_Type            : TREE;
      Activate_Tasks      : Boolean := False;
      Max_Align           : Natural := 8;
      Allow_Stack_Dyn_Arr : Boolean := False)
   is
      RT  : constant TREE := Subst_Resolve_Type (Ctx, Dst_Type);
      BT  : constant TREE := Subst_Base_Type (Ctx, RT);
      DTI : constant Type_Info := Get_Type_Info (Ctx, RT);
      Ptr_Al : constant Natural := Max_Nat (1, Min_Nat (Target_Ptr_Align (Ctx), Max_Align));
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
            Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI.Byte_Size) & ", align " & Img (Max_Nat (1, Min_Nat (Max_Nat (1, DTI.Align), Max_Align))));
         end if;
         -- 1. Discriminants (constrained values take precedence over default values)
         declare
            FIdx        : Natural := 0;
            DS          : constant TREE := D (SM_DISCRIMINANT_S, BT);
            ND          : TREE := CONST_VOID;
            NDL         : SEQ_TYPE := MAKE;
            Bound_Discs : Temp_Var_Scope;
         begin
            if KIND (RT) = DN_CONSTRAINED_RECORD then
               ND := D (SM_NORMALIZED_DSCRMT_S, RT);
            end if;
            if not Is_Void_Tree (ND) then
               NDL := LIST (ND);
            end if;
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
                                    Has_DFE : constant Boolean := Field_Maps.Contains (Ctx.Fields, DK);
                                    DFE     : Field_Entry;
                                    Is_BF_D : Boolean := False;
                                 begin
                                    if Has_DFE then
                                       DFE     := Field_Maps.Element (Ctx.Fields, DK);
                                       Is_BF_D := Uses_Bitfield_Access (Ctx, DFE, CT);
                                    end if;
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
                                             SD_I64   : Unbounded_String;
                                             Found_SD : Boolean := False;
                                          begin
                                             if KIND (RT) = DN_CONSTRAINED_RECORD then
                                                Try_Load_Saved_Disc_I64 (Ctx, RT, FIdx + 1, CT, SD_I64, Found_SD);
                                             end if;
                                             if Found_SD then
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
                                                MVR   : constant String := Emit_Mem_Encode_Scalar (Ctx, To_String (VR), To_String (CTI.Pir_Type), CT);
                                                D_Al  : Natural := CTI.Align;
                                             begin
                                                if Has_DFE then
                                                   D_Al := Explicit_Field_Align (DFE, CTI.Align);
                                                end if;
                                                Emit_Inst (Ctx.E,
                                                  "store." & To_String (CTI.Pir_Type) & " " & MVR &
                                                  ", " & FP & ", align " & Img (Max_Nat (1, Min_Nat (Max_Align, D_Al))));
                                             end;
                                          end if;
                                       end;
                                    end if;
                                    -- Temporarily bind discriminant in Ctx.Vars so component default
                                    -- expressions referencing this discriminant read from FP / bitfield!
                                    -- When constrained to a static discrete value, bind as VK_Const_Int so
                                    -- dependent array bounds & defaults fold to compile-time constants.
                                    DVInfo.Pir_Type   := CTI.Pir_Type;
                                    DVInfo.Ada_Type   := CT;
                                    DVInfo.Owner_Subp := Ctx.Cur_Subp_Key;
                                    declare
                                       Disc_St : Boolean := False;
                                       Disc_V  : Integer_64 := 0;
                                    begin
                                       if not Is_Void_Tree (Init_E) and then not Is_BF_D
                                         and then Is_Discrete_Type (CT)
                                       then
                                          Eval_Static_Int_Ctx (Ctx, Init_E, Disc_V, Disc_St);
                                       end if;
                                       if Disc_St then
                                          DVInfo.Kind      := VK_Const_Int;
                                          DVInfo.Const_I64 := Disc_V;
                                          DVInfo.Align     := CTI.Align;
                                       elsif Is_BF_D then
                                          DVInfo.Kind        := VK_Local_Alloca;
                                          DVInfo.Pir_Name    := To_Unbounded_String (Dst_Ptr);
                                          DVInfo.Is_Bitfield := True;
                                          DVInfo.BF_FE       := DFE;
                                          DVInfo.Align       := 1;
                                       else
                                          DVInfo.Kind     := VK_Local_Alloca;
                                          DVInfo.Pir_Name := To_Unbounded_String (FP);
                                          if Has_DFE then
                                             DVInfo.Align := Explicit_Field_Align (DFE, CTI.Align);
                                          else
                                             DVInfo.Align := CTI.Align;
                                          end if;
                                       end if;
                                    end;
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
                  Has_FE      : constant Boolean := Field_Maps.Contains (Ctx.Fields, CID_K);
                  FE          : Field_Entry;
                  Ov          : Var_Saved_Overlay;
                  FP          : Unbounded_String;
                  Comp_Al     : Natural;
                  Desc_Al     : Natural;
               begin
                  if not Has_FE and then Fallback_Idx < 0 then
                     return;
                  end if;
                  if Has_FE then
                     FE := Field_Maps.Element (Ctx.Fields, CID_K);
                  end if;
                  if Has_FE and then FE.Has_Explicit_Offset then
                     Comp_Al := 1;
                     Desc_Al := 1;
                  else
                     Comp_Al := Max_Nat (1, Min_Nat (Max_Align, Max_Nat (1, CTI.Align)));
                     Desc_Al := Max_Nat (1, Min_Nat (Max_Align, 8));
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
                     CT_R     : constant TREE := Subst_Resolve_Type (Ctx, CT);
                     DT_C     : TREE := CONST_VOID;
                     Rec_BT_D : constant TREE := Subst_Base_Type (Ctx, Dst_Type);
                  begin
                     if not Is_Void_Tree (CT_R) and then KIND (CT_R) = DN_CONSTRAINED_ACCESS then
                        DT_C := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, CT_R));
                     end if;
                     if not Is_Void_Tree (DT_C)
                       and then not Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, Tree_Key (DT_C))
                       and then not Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Tree_Key (DT_C))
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
                        Emit_Alloc_And_Store_Dyn_Arr_Desc (Ctx, To_String (FP), CT, CTI, Firsts, Lasts, Tot64, DataP,
                          Desc_Al => Desc_Al, Allow_Stack_Alloc => Allow_Stack_Dyn_Arr);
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
                                 MVR  : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, DP, CT);
                                 C_Al : Natural := CTI.Align;
                              begin
                                 if Has_FE then
                                    C_Al := Explicit_Field_Align (FE, CTI.Align);
                                 end if;
                                 Emit_Inst (Ctx.E,
                                   "store." & DP & " " & MVR & ", " & To_String (FP) & ", align " &
                                   Img (Max_Nat (1, Min_Nat (Max_Align, C_Al))));
                              end;
                           end if;
                        end;
                     else
                        Emit_Init_Nested_Comp (Ctx, To_String (FP), CT, CTI, IE, Comp_Al => Comp_Al, Desc_Al => Desc_Al);
                     end if;
                  elsif Elem_Needs_Default_Init (Ctx, CT, CTI) then
                     Emit_Default_Init (Ctx, To_String (FP), CT, Activate_Tasks => Activate_Tasks, Max_Align => Comp_Al);
                  end if;

                  Pop_Var_Saved_Overlay (Ctx, Ov);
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
                     if not Var_Maps.Contains (Ctx.Vars, DK) then
                        DK := Lookup_Record_Field_Key (Ctx, Dst_Type, DDef);
                     end if;
                     if Var_Maps.Contains (Ctx.Vars, DK) then
                        declare
                           DV  : constant Var_Info := Var_Maps.Element (Ctx.Vars, DK);
                           D64 : Unbounded_String;
                           procedure Handle_Var (C : Context; VCL : TREE) is
                              pragma Unreferenced (C);
                              procedure Visit_VC (VCID : TREE; VDecl : TREE) is
                              begin
                                 Emit_Init_Rec_Comp (VCID, D (AS_EXP, VDecl), Fallback_Idx => -1);
                              end Visit_VC;
                              procedure Walk_VComps is new For_Each_Comp_Decl (On_Comp_Id => Visit_VC);
                           begin
                              if not Is_Void_Tree (VCL) then
                                 Walk_VComps (VCL);
                                 if not Is_Void_Tree (D (AS_VARIANT_PART, VCL)) then
                                    Emit_Variant_Part_Default_Init (D (AS_VARIANT_PART, VCL));
                                 end if;
                              end if;
                           end Handle_Var;
                           procedure Dispatch_V is new Emit_Dispatch_Variant_Part (On_Variant => Handle_Var);
                        begin
                           if DV.Kind = VK_Const_Int then
                              D64 := To_Unbounded_String (Emit_Int_Const (Ctx, DV.Const_I64, "i64", "vdv"));
                           elsif DV.Is_Bitfield then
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
                                 Emit_Inst (Ctx.E, DVal & " = load." & To_String (DV.Pir_Type) & " " & To_String (DV.Pir_Name) & ", align " & Img (Max_Nat (1, Min_Nat (Max_Align,
                                    DV.Align))));
                                 DDec := To_Unbounded_String (Emit_Mem_Decode_Scalar (Ctx, DVal, To_String (DV.Pir_Type), DV.Ada_Type));
                                 D64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (DDec), To_String (DV.Pir_Type), DV.Ada_Type));
                              end;
                           end if;
                           Dispatch_V (Ctx, VP, To_String (D64), DV.Ada_Type, "vdi");
                        end;
                     end if;
                  end;
               end Emit_Variant_Part_Default_Init;

               procedure Visit_Fixed_Comp (CID : TREE; Decl : TREE) is
               begin
                  Emit_Init_Rec_Comp (CID, D (AS_EXP, Decl), Fallback_Idx => FIdx);
                  FIdx := FIdx + 1;
               end Visit_Fixed_Comp;
               procedure Walk_Fixed_Comps is new For_Each_Comp_Decl (On_Comp_Id => Visit_Fixed_Comp);
            begin
               if not Is_Void_Tree (CL) then
                  Walk_Fixed_Comps (CL);
                  if not Is_Void_Tree (D (AS_VARIANT_PART, CL)) then
                     Emit_Variant_Part_Default_Init (D (AS_VARIANT_PART, CL));
                  end if;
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
              Desc_Al => Min_Nat (8, Max_Align), Check_Base_Bounds => False);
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
                  St_Ok : Boolean;
               begin
                  Cg_Expr_Arrays.Static_Array_Total_Elems (DTI, N_Tot, St_Ok);
                  if St_Ok and then N_Tot > 0 then
                     Emit_Default_Init_Array_Loop (Ctx, Dst_Ptr, Img (Long_Integer (N_Tot)), DTI.Elem_Type, ETI,
                       Activate_Tasks => Activate_Tasks,
                       Max_Align      => Max_Nat (1, Min_Nat (Max_Align, Max_Nat (1, ETI.Align))));
                  end if;
               end;
            elsif DTI.Byte_Size > 0 and then DTI.Byte_Size <= 65_536 then
               -- Zero uninitialized local scalar/enum arrays (e.g. String in cc3126a) so
               -- reading an uninitialized Character element cannot hit stack garbage > 127.
               Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Img (DTI.Byte_Size) & ", align " & Img (Max_Nat (1, Min_Nat (Max_Nat (1, DTI.Align), Max_Align))));
            end if;
         end;
      end if;
   end Emit_Default_Init;

   procedure Try_Emit_Single_Block_Rec_Alloc
     (Ctx     : Context;
      Alloc_T : TREE;
      Out_Ptr : out Unbounded_String;
      Handled : out Boolean)
   is
      RT  : constant TREE := Subst_Resolve_Type (Ctx, Alloc_T);
      BT  : constant TREE := Subst_Base_Type (Ctx, RT);
      DTI : Type_Info;

      Max_SBA_Discs : constant Natural := 8;
      Max_SBA_Dyns  : constant Natural := 4;

      type Disc_Rec is record
         DK       : Unsigned_32 := 0;
         CT       : TREE := CONST_VOID;
         CTI      : Type_Info;
         Init_E   : TREE := CONST_VOID;
         FIdx     : Natural := 0;
         Has_FE   : Boolean := False;
         FE       : Field_Entry;
         Val_Reg  : Unbounded_String;
         Is_Const : Boolean := False;
         Const_V  : Integer_64 := 0;
      end record;

      type Dyn_Comp_Rec is record
         CID     : TREE := CONST_VOID;
         CID_K   : Unsigned_32 := 0;
         CT      : TREE := CONST_VOID;
         CTI     : Type_Info;
         FIdx    : Natural := 0;
         Has_FE  : Boolean := False;
         FE      : Field_Entry;
         Desc_Al : Natural := 8;
         EAl     : Natural := 1;
         ESz     : Natural := 1;
         ND_A    : Natural := 1;
         Firsts  : Str_Array_4;
         Lasts   : Str_Array_4;
         Tot64   : Unbounded_String;
         Byt     : Unbounded_String;
         Off_Reg : Unbounded_String;
      end record;

      Discs    : array (1 .. Max_SBA_Discs) of Disc_Rec;
      N_Discs  : Natural := 0;
      Dyns     : array (1 .. Max_SBA_Dyns) of Dyn_Comp_Rec;
      N_Dyns   : Natural := 0;
      Ok       : Boolean := True;
      CL       : TREE;
      DS       : TREE;
      ND_List  : SEQ_TYPE := MAKE;
      FIdx_Cur : Natural := 0;
      Bound_D  : Temp_Var_Scope;
      Ptr_R    : Unbounded_String;
      Cur_Sz   : Unbounded_String;
      Max_Al   : Natural := 1;
   begin
      Out_Ptr := Null_Unbounded_String;
      Handled := False;
      if Is_Void_Tree (RT) or else KIND (RT) /= DN_CONSTRAINED_RECORD
        or else Is_Void_Tree (BT) or else KIND (BT) /= DN_RECORD
      then
         return;
      end if;
      DTI := Get_Type_Info (Ctx, RT);
      if DTI.Kind /= TK_Record then
         return;
      end if;
      DS := D (SM_DISCRIMINANT_S, BT);
      CL := D (SM_COMP_LIST, BT);
      if Is_Void_Tree (DS) or else Is_Void_Tree (CL) then
         return;
      end if;
      -- Require no variant part so all fixed components are unconditionally active
      if not Is_Void_Tree (D (AS_VARIANT_PART, CL)) then
         return;
      end if;
      if not Is_Void_Tree (D (SM_NORMALIZED_DSCRMT_S, RT)) then
         ND_List := LIST (D (SM_NORMALIZED_DSCRMT_S, RT));
      end if;

      -- 1. Inspect discriminants (must fit in Max_SBA_Discs and have no bitfield rep)
      declare
         DL : SEQ_TYPE := LIST (DS);
         DD : TREE;
      begin
         while not IS_EMPTY (DL) and then Ok loop
            POP (DL, DD);
            if KIND (DD) = DN_DSCRMT_DECL then
               declare
                  NS    : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                  DID   : TREE;
                  Def_E : constant TREE := D (AS_EXP, DD);
               begin
                  while not IS_EMPTY (NS) and then Ok loop
                     POP (NS, DID);
                     if N_Discs >= Max_SBA_Discs then
                        Ok := False;
                     else
                        N_Discs := N_Discs + 1;
                        declare
                           DR : Disc_Rec;
                        begin
                           DR.DK     := Tree_Key (Canonical_Def (DID));
                           DR.CT     := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DID));
                           DR.CTI    := Get_Type_Info (Ctx, DR.CT);
                           DR.Init_E := D (SM_INIT_EXP, DID);
                           if Is_Void_Tree (DR.Init_E) then
                              DR.Init_E := Def_E;
                           end if;
                           if not IS_EMPTY (ND_List) then
                              POP (ND_List, DR.Init_E);
                           end if;
                           DR.FIdx   := FIdx_Cur;
                           DR.Has_FE := Field_Maps.Contains (Ctx.Fields, DR.DK);
                           if DR.Has_FE then
                              DR.FE := Field_Maps.Element (Ctx.Fields, DR.DK);
                              if Uses_Bitfield_Access (Ctx, DR.FE, DR.CT) then
                                 Ok := False;
                              end if;
                           end if;
                           Discs (N_Discs) := DR;
                           FIdx_Cur := FIdx_Cur + 1;
                        end;
                     end if;
                  end loop;
               end;
            end if;
         end loop;
      end;
      if not Ok or else N_Discs = 0 then
         return;
      end if;

      -- 2. Inspect fixed components: collect top-level uninitialized dynamic constrained arrays
      declare
         procedure Inspect_Comp (CID : TREE; Decl : TREE) is
            CID_K : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
            CT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
            CTI   : constant Type_Info := Get_Type_Info (Ctx, CT);
            IE    : constant TREE := D (AS_EXP, Decl);
            CT_R  : constant TREE := Subst_Resolve_Type (Ctx, CT);
         begin
            if not Ok then
               return;
            end if;
            -- Skip records with constrained access components needing subtype elab checks or complex init
            if not Is_Void_Tree (CT_R) and then KIND (CT_R) = DN_CONSTRAINED_ACCESS then
               Ok := False;
               return;
            end if;
            if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic then
               if not Is_Void_Tree (IE) or else N_Dyns >= Max_SBA_Dyns then
                  Ok := False;
                  return;
               end if;
               declare
                  ETI : constant Type_Info := Get_Type_Info (Ctx, CTI.Elem_Type);
               begin
                  if Elem_Needs_Default_Init (Ctx, CTI.Elem_Type, ETI) then
                     Ok := False;
                     return;
                  end if;
                  N_Dyns := N_Dyns + 1;
                  declare
                     DC : Dyn_Comp_Rec;
                  begin
                     DC.CID    := CID;
                     DC.CID_K  := CID_K;
                     DC.CT     := CT;
                     DC.CTI    := CTI;
                     DC.FIdx   := FIdx_Cur;
                     DC.Has_FE := Field_Maps.Contains (Ctx.Fields, CID_K);
                     if DC.Has_FE then
                        DC.FE := Field_Maps.Element (Ctx.Fields, CID_K);
                     end if;
                     if DC.Has_FE and then DC.FE.Has_Explicit_Offset then
                        DC.Desc_Al := 1;
                     else
                        DC.Desc_Al := 8;
                     end if;
                     DC.EAl  := Elem_Storage_Align (Ctx, ETI);
                     DC.ESz  := Elem_Storage_Size (Ctx, ETI);
                     DC.ND_A := Max_Nat (1, Min_Nat (CTI.NDims, Max_Array_Dims));
                     Dyns (N_Dyns) := DC;
                  end;
               end;
            elsif not Is_Void_Tree (IE) then
               -- Default expression on non-dyn-array component: allow only scalar or access default
               if CTI.Kind /= TK_Scalar then
                  Ok := False;
                  return;
               end if;
            elsif not Is_Access_Type (CT) and then CTI.Kind /= TK_Scalar then
               -- Uninitialized non-scalar non-access component (e.g. nested record/array): fall back
               Ok := False;
               return;
            end if;
            FIdx_Cur := FIdx_Cur + 1;
         end Inspect_Comp;
         procedure Walk_Inspect is new For_Each_Comp_Decl (On_Comp_Id => Inspect_Comp);
      begin
         Walk_Inspect (CL);
      end;
      if not Ok or else N_Dyns = 0 then
         return;
      end if;

      -- 3. Phase A: Evaluate discriminants BEFORE allocation and bind in Ctx.Vars
      Max_Al := Max_Nat (1, DTI.Align);
      for I in 1 .. N_Discs loop
         declare
            SD_I64   : Unbounded_String;
            Found_SD : Boolean := False;
            DVInfo   : Var_Info;
         begin
            Try_Load_Saved_Disc_I64 (Ctx, RT, I, Discs (I).CT, SD_I64, Found_SD);
            if Found_SD then
               Discs (I).Val_Reg := To_Unbounded_String
                 (Emit_Int_Convert (Ctx, To_String (SD_I64), "i64", To_String (Discs (I).CTI.Pir_Type)));
            elsif not Is_Void_Tree (Discs (I).Init_E) then
               declare
                  DV : constant Expr_Val := Emit_Expr (Ctx, Discs (I).Init_E, Discs (I).CT);
               begin
                  Discs (I).Val_Reg := To_Unbounded_String
                    (Emit_Typed_Scalar_Convert
                       (Ctx, To_String (DV.Reg), DV.Ada_Type, To_String (DV.Pir_Type),
                        Discs (I).CT, To_String (Discs (I).CTI.Pir_Type), Check_Range => True));
               end;
               if Is_Discrete_Type (Discs (I).CT) then
                  Eval_Static_Int_Ctx (Ctx, Discs (I).Init_E, Discs (I).Const_V, Discs (I).Is_Const);
               end if;
            else
               Discs (I).Val_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, To_String (Discs (I).CTI.Pir_Type), "dz"));
            end if;
            DVInfo.Pir_Type   := Discs (I).CTI.Pir_Type;
            DVInfo.Ada_Type   := Discs (I).CT;
            DVInfo.Owner_Subp := Ctx.Cur_Subp_Key;
            DVInfo.Align      := Discs (I).CTI.Align;
            if Discs (I).Is_Const then
               DVInfo.Kind      := VK_Const_Int;
               DVInfo.Const_I64 := Discs (I).Const_V;
            else
               DVInfo.Kind     := VK_Param_Val;
               DVInfo.Pir_Name := Discs (I).Val_Reg;
            end if;
            Bind_Temp_Var (Ctx, Bound_D, Discs (I).DK, DVInfo);
         end;
      end loop;

      -- 4. Phase B: Evaluate bounds, check base index constraints, and compute single-block size
      declare
         Has_Saved_D : constant Boolean := Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, Tree_Key (RT));
         All_Fit_I32 : Boolean := (N_Dyns = 1);
      begin
      for J in 1 .. N_Dyns loop
         declare
            Ov  : Var_Saved_Overlay;
            BA  : constant TREE := Subst_Base_Type (Ctx, Dyns (J).CT);
            BTI : Type_Info := Dyns (J).CTI;
            Fit : Boolean := False;
         begin
            Push_Comp_Saved_Overlay (Ctx, Dyns (J).CID_K, Dyns (J).CT, Dyns (J).CTI, Ov);
            if not Is_Void_Tree (BA) and then KIND (BA) = DN_ARRAY then
               BTI := Get_Type_Info (Ctx, BA);
            end if;
            if Dyns (J).ND_A = 1 and then BTI.NDims >= 1 and then not Is_Void_Tree (BTI.Dims (1).Idx_Type) then
               declare
                  IBT : constant TREE := Subst_Base_Type (Ctx, BTI.Dims (1).Idx_Type);
               begin
                  Fit := not Is_Void_Tree (IBT) and then Is_Discrete_Type (IBT) and then Scalar_Bits (IBT) <= 32;
               end;
            end if;
            if not Fit or else Dyns (J).ESz > 1_000_000_000 then
               All_Fit_I32 := False;
            end if;
            for D_I in 1 .. Dyns (J).ND_A loop
               Emit_Index_Bounds (Ctx, Dyns (J).CTI.Dims (D_I).Idx_Type, Dyns (J).Firsts (D_I), Dyns (J).Lasts (D_I));
               if Ctx.Enable_Checks and then not Has_Saved_D
                 and then D_I <= BTI.NDims and then not Is_Void_Tree (BTI.Dims (D_I).Idx_Type)
               then
                  Emit_Non_Null_Index_Check
                    (Ctx, To_String (Dyns (J).Firsts (D_I)), To_String (Dyns (J).Lasts (D_I)), BTI.Dims (D_I).Idx_Type);
               end if;
            end loop;
            Emit_Array_Byte_Size_I64
              (Ctx, Dyns (J).Firsts, Dyns (J).Lasts, Dyns (J).ND_A, Dyns (J).ESz,
               Dyns (J).Tot64, Dyns (J).Byt, Is_Bit_Packed => Dyns (J).CTI.Is_Bit_Packed,
               Idx_Fits_I32 => Fit);
            Pop_Var_Saved_Overlay (Ctx, Ov);
            if Dyns (J).EAl > Max_Al then
               Max_Al := Dyns (J).EAl;
            end if;
         end;
      end loop;

      -- Accumulate total size = Align_Up(DTI.Byte_Size, EAl_1) + Byt_1 + ...
      declare
         Base_Sz : constant Natural := Max_Nat (1, DTI.Byte_Size);
         A1      : constant Natural := Max_Nat (1, Dyns (1).EAl);
         Hdr_Al  : constant Natural := ((Base_Sz + A1 - 1) / A1) * A1;
      begin
         Cur_Sz := To_Unbounded_String (Img (Hdr_Al));
      end;
      for J in 1 .. N_Dyns loop
         if J > 1 and then Dyns (J).EAl > 1 then
            declare
               Al_M1 : constant Natural := Dyns (J).EAl - 1;
               A1    : constant String := Next_Reg (Ctx.E, "sbaa");
               Ov1   : constant String := Next_Reg (Ctx.E, "sbao");
               A2    : constant String := Next_Reg (Ctx.E, "sbam");
            begin
               Emit_Inst (Ctx.E, A1 & ", " & Ov1 & " = add_ovf_s.i64 " & To_String (Cur_Sz) & ", " & Img (Al_M1));
               if Ctx.Enable_Checks then
                  Emit_Check_Fail_If (Ctx, Ov1, Storage_Error_Tag (Ctx));
               end if;
               Emit_Inst (Ctx.E, A2 & " = and.i64 " & A1 & ", " & Img (-Integer (Dyns (J).EAl)));
               Cur_Sz := To_Unbounded_String (A2);
            end;
         end if;
         Dyns (J).Off_Reg := Cur_Sz;
         declare
            Nxt : constant String := Next_Reg (Ctx.E, "sbas");
         begin
            if All_Fit_I32 and then DTI.Byte_Size <= 1_000_000 then
               Emit_Inst (Ctx.E, Nxt & " = add.i64 " & To_String (Cur_Sz) & ", " & To_String (Dyns (J).Byt));
            else
               declare
                  Ovf : constant String := Next_Reg (Ctx.E, "sbof");
               begin
                  Emit_Inst (Ctx.E, Nxt & ", " & Ovf & " = add_ovf_s.i64 " & To_String (Cur_Sz) & ", " & To_String (Dyns (J).Byt));
                  if Ctx.Enable_Checks then
                     Emit_Check_Fail_If (Ctx, Ovf, Storage_Error_Tag (Ctx));
                  end if;
               end;
            end if;
            Cur_Sz := To_Unbounded_String (Nxt);
         end;
      end loop;
      end;

      -- 5. Phase C: ONE single heap allocation for header + inline dynamic array payload(s)!
      if Max_Al > 16 then
         Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", To_String (Cur_Sz) & ", " & Img (Max_Al), "ptr", Ptr_R);
      else
         Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", To_String (Cur_Sz), "ptr", Ptr_R);
      end if;

      -- 6. Store discriminants into header
      for I in 1 .. N_Discs loop
         declare
            FP   : constant String := Next_Reg (Ctx.E, "dfp");
            MVR  : constant String := Emit_Mem_Encode_Scalar (Ctx, To_String (Discs (I).Val_Reg), To_String (Discs (I).CTI.Pir_Type), Discs (I).CT);
            D_Al : Natural := Discs (I).CTI.Align;
         begin
            if Discs (I).Has_FE and then (Discs (I).FE.In_Union or else Discs (I).FE.Has_Explicit_Offset) then
               declare
                  Off_R : constant String := Next_Reg (Ctx.E, "ddo");
               begin
                  Emit_Inst (Ctx.E, Off_R & " = const.i64 " & Img (Discs (I).FE.Byte_Offset));
                  Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & To_String (Ptr_R) & ", " & Off_R & " [inbounds]");
               end;
            else
               Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (DTI.Pir_Type) & ", " & To_String (Ptr_R) & ", " & Img (Discs (I).FIdx));
            end if;
            if Discs (I).Has_FE then
               D_Al := Explicit_Field_Align (Discs (I).FE, Discs (I).CTI.Align);
            end if;
            Emit_Inst (Ctx.E, "store." & To_String (Discs (I).CTI.Pir_Type) & " " & MVR & ", " & FP & ", align " & Img (Max_Nat (1, D_Al)));
         end;
      end loop;

      -- 7. Store inline-offset descriptors for each dynamic constrained array component
      for J in 1 .. N_Dyns loop
         declare
            FP   : Unbounded_String;
            DP   : constant String := Next_Reg (Ctx.E, "sbad");
         begin
            if Dyns (J).Has_FE then
               FP := To_Unbounded_String (Emit_Field_Addr (Ctx, To_String (Ptr_R), To_String (DTI.Pir_Type), Dyns (J).FE, "cfp"));
            else
               declare
                  FP_R : constant String := Next_Reg (Ctx.E, "cfp");
               begin
                  Emit_Inst (Ctx.E, FP_R & " = field_ptr " & To_String (DTI.Pir_Type) & ", " & To_String (Ptr_R) & ", " & Img (Dyns (J).FIdx));
                  FP := To_Unbounded_String (FP_R);
               end;
            end if;
            Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (Ptr_R) & ", " & To_String (Dyns (J).Off_Reg) & " [inbounds]");
            Emit_Store_Arr_Desc (Ctx, To_String (FP), DP, Dyns (J).Firsts, Dyns (J).Lasts, Dyns (J).ND_A,
              Desc_Ty => Get_Arr_Desc_Type (Ctx, Dyns (J).ND_A),
              Align   => Max_Nat (1, Min_Nat (Target_Arr_Desc_Align (Ctx), Dyns (J).Desc_Al)));
         end;
      end loop;

      -- 8. Initialize remaining non-dynamic-array fixed components
      declare
         Init_Idx : Natural := N_Discs;

         procedure Init_Other_Comp (CID : TREE; Decl : TREE) is
            CID_K : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
            CT    : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
            CTI   : constant Type_Info := Get_Type_Info (Ctx, CT);
            IE    : constant TREE := D (AS_EXP, Decl);
            Has_F : constant Boolean := Field_Maps.Contains (Ctx.Fields, CID_K);
            FE    : Field_Entry;
            FP    : Unbounded_String;
         begin
            if CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic then
               Init_Idx := Init_Idx + 1;
               return;
            end if;
            if Has_F then
               FE := Field_Maps.Element (Ctx.Fields, CID_K);
               FP := To_Unbounded_String (Emit_Field_Addr (Ctx, To_String (Ptr_R), To_String (DTI.Pir_Type), FE, "cfp"));
            else
               declare
                  FP_R : constant String := Next_Reg (Ctx.E, "cfp");
               begin
                  Emit_Inst (Ctx.E, FP_R & " = field_ptr " & To_String (DTI.Pir_Type) & ", " & To_String (Ptr_R) & ", " & Img (Init_Idx));
                  FP := To_Unbounded_String (FP_R);
               end;
            end if;
            if not Is_Void_Tree (IE) then
               declare
                  V  : constant Expr_Val := Emit_Expr (Ctx, IE, CT);
                  DP : constant String := To_String (CTI.Pir_Type);
                  VR : constant String :=
                    Emit_Typed_Scalar_Convert
                      (Ctx, To_String (V.Reg), V.Ada_Type, To_String (V.Pir_Type),
                       CT, DP, Check_Range => True);
               begin
                  Emit_Discriminant_Check (Ctx, VR, CT, Is_Access => True);
                  if Has_F and then Uses_Bitfield_Access (Ctx, FE, CT) then
                     Emit_Bitfield_Store (Ctx, To_String (Ptr_R), FE, VR, DP, CT);
                  else
                     declare
                        MVR  : constant String := Emit_Mem_Encode_Scalar (Ctx, VR, DP, CT);
                        C_Al : Natural := CTI.Align;
                     begin
                        if Has_F then
                           C_Al := Explicit_Field_Align (FE, CTI.Align);
                        end if;
                        Emit_Inst (Ctx.E, "store." & DP & " " & MVR & ", " & To_String (FP) & ", align " & Img (Max_Nat (1, C_Al)));
                     end;
                  end if;
               end;
            elsif Is_Access_Type (CT) then
               Emit_Inst (Ctx.E, "store.ptr 0, " & To_String (FP) & ", align " & Al_Ptr (Ctx));
            end if;
            Init_Idx := Init_Idx + 1;
         end Init_Other_Comp;
         procedure Walk_Init_Other is new For_Each_Comp_Decl (On_Comp_Id => Init_Other_Comp);
      begin
         Walk_Init_Other (CL);
      end;

      Restore_Temp_Vars (Ctx, Bound_D);
      Out_Ptr := Ptr_R;
      Handled := True;
   end Try_Emit_Single_Block_Rec_Alloc;

end Cg_Expr_Composite;
