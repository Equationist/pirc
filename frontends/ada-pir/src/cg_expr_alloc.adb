-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Arrays;
with Cg_Expr_Checks;
with Cg_Expr_Composite;

package body Cg_Expr_Alloc is

   function Alloc_Type_Contains_Task (Ctx : Context; Raw_T : TREE) return Boolean is
      function Res_T (T : TREE) return TREE is
      begin
         return Subst_Resolve_Type (Ctx, T);
      end Res_T;
      function Bas_T (T : TREE) return TREE is
      begin
         return Subst_Base_Type (Ctx, T);
      end Bas_T;
      function Check_Task is new Type_Contains_Task_Generic (Resolve_T => Res_T, Base_T => Bas_T);
   begin
      return Check_Task (Raw_T);
   end Alloc_Type_Contains_Task;

   function Emit_Clamp_Alloc_Size_I64
     (Ctx       : Context;
      Bytes_Reg : String;
      Min_Align : Natural := 1;
      Prefix    : String := "al") return String
   is
      Nz  : constant String := Next_Reg (Ctx.E, Prefix & "nz");
      AlB : constant String := Next_Reg (Ctx.E, Prefix & "sz");
   begin
      Emit_Inst (Ctx.E, Nz & " = cmp_gt_s.i64 " & Bytes_Reg & ", 0");
      Emit_Inst (Ctx.E, AlB & " = select.i64 " & Nz & ", " & Bytes_Reg & ", " & Img (Max_Nat (1, Min_Align)));
      return AlB;
   end Emit_Clamp_Alloc_Size_I64;

   procedure Emit_Temp_Buffer_Begin
     (Ctx          : Context;
      Byte_Sz      : String;
      Align        : Natural;
      Static_Bytes : Natural;
      Buf_Ptr      : out Unbounded_String;
      SS_Mark      : out Unbounded_String;
      Used_SS      : out Boolean)
   is
      Al     : constant Natural := Max_Nat (1, Align);
      Use_SS : constant Boolean := Static_Bytes = 0 or else Static_Bytes > 4096;
   begin
      SS_Mark := Null_Unbounded_String;
      Used_SS := Use_SS;
      if Use_SS then
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "i64", SS_Mark, Nounwind => True);
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Byte_Sz & ", " & Img (Al), "ptr", Buf_Ptr);
      else
         declare
            TR : constant String := Next_Reg (Ctx.E, "tbuf");
         begin
            Emit_Entry_Alloca (Ctx.E, TR & " = alloca array(" & Img (Static_Bytes) & ", i8), align " & Img (Al));
            Buf_Ptr := To_Unbounded_String (TR);
         end;
      end if;
   end Emit_Temp_Buffer_Begin;

   procedure Emit_Temp_Buffer_End
     (Ctx     : Context;
      SS_Mark : String;
      Used_SS : Boolean)
   is
      Dummy : Unbounded_String;
   begin
      if Used_SS then
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", SS_Mark, "", Dummy, Nounwind => True);
      end if;
   end Emit_Temp_Buffer_End;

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
            if U32_Str_Maps.Contains (Ctx.Pool_Used_Syms, Tree_Key (PI.Owner_Type)) then
               PI.Used_Sym := U32_Str_Maps.Element (Ctx.Pool_Used_Syms, Tree_Key (PI.Owner_Type));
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
     (Ctx : Context;
      PI  : Storage_Pool_Info) return String
   is
      OK : constant Unsigned_32 := Tree_Key (PI.Owner_Type);
   begin
      if not PI.Is_Lib_Pool and then Saved_Expr_Maps.Contains (Ctx.Pool_Used_Locals, OK) then
         declare
            PE : constant Saved_Expr_Info := Saved_Expr_Maps.Element (Ctx.Pool_Used_Locals, OK);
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
                        Emit_Inst (Ctx.E, LP & " = load.ptr " & SP & ", align " & Al_Ptr (Ctx));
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
            Add_Global_Decl (Ctx.E, PSym, Format_Extern_Data (PSym, "i64", Target_Scalar_Align (Ctx, 8)));
         else
            Add_Global_Decl (Ctx.E, PSym, Format_Data_Item ("", PSym, "i64", ".i64 0", Target_Scalar_Align (Ctx, 8)));
         end if;
         Emit_Inst (Ctx.E, UP & " = addr " & PSym);
         return UP;
      end;
   end Emit_Pool_Used_Ptr;

   function Emit_Load_Storage_Size_I64
     (Ctx         : Context;
      PI          : Storage_Pool_Info;
      Target_Type : TREE := CONST_VOID) return String
   is
   begin
      if PI.Is_Lib_Pool and then Length (PI.SS_Sym) > 0
        and then not Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, Tree_Key (PI.SS_Expr))
        and then not Has_Static_Val (Safe_SM_Value (PI.SS_Expr))
      then
         declare
            SSym : constant String := To_String (PI.SS_Sym);
            SGA  : constant String := Next_Reg (Ctx.E, "sspa");
            SGV  : constant String := Next_Reg (Ctx.E, "sspv");
         begin
            Add_Global_Decl (Ctx.E, SSym, Format_Extern_Data (SSym, "i64", Target_Scalar_Align (Ctx, 8)));
            Emit_Inst (Ctx.E, SGA & " = addr " & SSym);
            Emit_Inst (Ctx.E, SGV & " = load.i64 " & SGA & ", align " & Al_I64 (Ctx));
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

   function Emit_Allocator_Expr
     (Ctx  : Context;
      Node : TREE) return Expr_Val
   is
      Res : Expr_Val;
      K   : constant NODE_NAME := KIND (Node);
      ET     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Node));
      Des_T  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, ET));
      Alloc_T : TREE := Des_T;
      Ptr_R  : Unbounded_String;

      type Alloc_Master_Guard is record
         Saved_M : Unbounded_String;
         Mst_R   : Unbounded_String;
         Mk_R    : Unbounded_String;
         L_Fail  : Unbounded_String;
      end record;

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
               if Access_Master_Maps.Contains (Ctx.Access_Masters, T_Key) then
                  Use_K := T_Key;
               elsif Access_Master_Maps.Contains (Ctx.Access_Masters, Tree_Key (Cur)) then
                  Use_K := Tree_Key (Cur);
               end if;
               if Use_K /= 0 then
                  declare
                     AMI : constant Access_Master_Info := Access_Master_Maps.Element (Ctx.Access_Masters, Use_K);
                     MV  : constant String := Next_Reg (Ctx.E, "amv");
                  begin
                     if Length (AMI.Local_Ptr) > 0 then
                        declare
                           MP : constant String :=
                             Cg_Expr_Checks.Emit_Local_Or_Captured_Ptr (Ctx, AMI.Owner_Subp, AMI.Local_Ptr, AMI.Cap_Slot, "amp");
                        begin
                           if MP'Length > 0 then
                              Emit_Inst (Ctx.E, MV & " = load.ptr " & MP & ", align " & Al_Ptr (Ctx));
                              return To_Unbounded_String (MV);
                           end if;
                        end;
                     end if;
                     if Length (AMI.Global_Sym) > 0 then
                        declare
                           MA : constant String := Emit_Sym_Addr (Ctx, To_String (AMI.Global_Sym), AMI.Is_Display, "ama");
                        begin
                           Emit_Inst (Ctx.E, MV & " = load.ptr " & MA & ", align " & Al_Ptr (Ctx));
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
                  MSym    : constant String := "@ada_accmst__" & Qualified_Ada_Name (Src_A);
                  Is_Disp : constant Boolean := not Is_Library_Level (Src_A);
                  MA      : Unbounded_String;
                  MV      : constant String := Next_Reg (Ctx.E, "amxv");
               begin
                  if Is_Disp then
                     Add_Global_Decl (Ctx.E, MSym, Format_Extern_Data (MSym, "i8", 1));
                  else
                     Add_Global_Decl (Ctx.E, MSym, Format_Extern_Data (MSym, "ptr", Target_Ptr_Align (Ctx)));
                  end if;
                  MA := To_Unbounded_String (Emit_Sym_Addr (Ctx, MSym, Is_Disp, "amxs"));
                  Emit_Inst (Ctx.E, MV & " = load.ptr " & To_String (MA) & ", align " & Al_Ptr (Ctx));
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

      procedure Begin_Alloc_Master_Guard (G : out Alloc_Master_Guard) is
         LG : Alloc_Master_Guard;
      begin
         LG.Saved_M := Ctx.Cur_Master_Reg;
         LG.Mst_R   := Resolve_Alloc_Master;
         LG.L_Fail  := To_Unbounded_String (Next_Label (Ctx.E, "alcf"));
         Ctx.Cur_Master_Reg := LG.Mst_R;
         Emit_Call_Or_Invoke (Ctx, "@__ada_master_mark", To_String (LG.Mst_R), "ptr", LG.Mk_R);
         Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => LG.L_Fail,
                               Current_Exn   => Null_Unbounded_String,
                               In_Handler    => False,
                               SS_Mark       => Null_Unbounded_String,
                               SP_Mark       => Null_Unbounded_String,
                               Is_Cleanup    => False));
         G := LG;
      end Begin_Alloc_Master_Guard;

      procedure End_Alloc_Master_Guard (G : Alloc_Master_Guard) is
         L_Done : constant String := Next_Label (Ctx.E, "alcd");
         Ex_R   : constant String := Next_Reg (Ctx.E, "alce");
         Dummy  : Unbounded_String;
      begin
         Handler_Vecs.Delete_Last (Ctx.Handlers);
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
      -- Helper: check exact bounds of an allocated constrained array against Des_T (c48007c, c48009d/e/h)
      procedure Check_Alloc_Arr_Des_Bounds (AF, AL : Str_Array_4; ND_A : Natural) is
      begin
         if Ctx.Enable_Checks and then not Is_Void_Tree (Des_T) and then KIND (Des_T) = DN_CONSTRAINED_ARRAY then
            declare
               DesTI  : constant Type_Info := Get_Type_Info (Ctx, Des_T);
               DF, DL : Str_Array_4;
               ND_D   : constant Natural := Min_Nat (ND_A, DesTI.NDims);
            begin
               for D_I in 1 .. ND_D loop
                  Emit_Index_Bounds (Ctx, DesTI.Dims (D_I).Idx_Type, DF (D_I), DL (D_I));
               end loop;
               Emit_Exact_Bounds_Check (Ctx, AF, AL, DF, DL, ND_D);
            end;
         end if;
      end Check_Alloc_Arr_Des_Bounds;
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
                 and then (KIND (ST) = DN_CONSTRAINED_ACCESS or else KIND (ST) = DN_CONSTRAINED_RECORD)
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
      if Cg_Expr_Arrays.Is_Access_To_Uncon_Array (Ctx, ET) then
         declare
            Base_Arr : constant TREE := Resolve_Type_Spec (Base_Type_Spec (Des_T));
            BTI      : constant Type_Info := Get_Type_Info (Ctx, Base_Arr);
            ETI      : constant Type_Info := Get_Type_Info (Ctx, BTI.Elem_Type);
            EAl      : constant Natural := Elem_Storage_Align (Ctx, ETI);
            ESz      : constant Natural := Elem_Storage_Size (Ctx, ETI);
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
                  if Src.NDims > 0 then
                     ND := Max_Nat (1, Min_Nat (Src.NDims, Max_Array_Dims));
                  else
                     ND := Max_Nat (1, Min_Nat (Max_Nat (1, BTI.NDims), Max_Array_Dims));
                  end if;
                  for D_Idx in 1 .. ND loop
                     Get_Array_Dim_Bounds (Ctx, Src, D_Idx, Firsts (D_Idx), Lasts (D_Idx));
                  end loop;
                  -- P3-3.15: Check base & designated bounds BEFORE charging storage pool via Emit_Acc_Alloc!
                  if Ctx.Enable_Checks then
                     for D_Idx in 1 .. Min_Nat (ND, BTI.NDims) loop
                        if not Is_Void_Tree (BTI.Dims (D_Idx).Idx_Type) then
                           Emit_Non_Null_Index_Check (Ctx, To_String (Firsts (D_Idx)), To_String (Lasts (D_Idx)), BTI.Dims (D_Idx).Idx_Type);
                        end if;
                     end loop;
                     Check_Alloc_Arr_Des_Bounds (Firsts, Lasts, ND);
                  end if;
                  Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt, Is_Bit_Packed => BTI.Is_Bit_Packed);
                  Emit_Acc_Alloc (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "qa"), Data_Ptr);
                  Emit_Copy_Composite (Ctx, To_String (Data_Ptr), Src, Base_Arr, No_Alias => True);
               end;
            else
               -- DN_SUBTYPE_ALLOCATOR for array: evaluate bounds from Alloc_T's SM_INDEX_SUBTYPE_S
               declare
                  Sub_S : TREE := CONST_VOID;
                  Tot64 : Unbounded_String;
                  Byt   : Unbounded_String;
               begin
                  if not Is_Void_Tree (Alloc_T) and then KIND (Alloc_T) = DN_CONSTRAINED_ARRAY then
                     Sub_S := D (SM_INDEX_SUBTYPE_S, Alloc_T);
                  end if;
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
                  Check_Alloc_Arr_Des_Bounds (Firsts, Lasts, ND);
                  Emit_Array_Byte_Size_I64 (Ctx, Firsts, Lasts, ND, ESz, Tot64, Byt, Is_Bit_Packed => BTI.Is_Bit_Packed);
                  Emit_Acc_Alloc (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt), EAl, "sa"), Data_Ptr);
                  -- Default-initialize & activate elements for unconstrained array of tasks/records/access/arrays (c85006e!)
                  if Elem_Needs_Default_Init (Ctx, BTI.Elem_Type, ETI) then
                     if Alloc_Type_Contains_Task (Ctx, BTI.Elem_Type) then
                        declare
                           G : Alloc_Master_Guard;
                        begin
                           Begin_Alloc_Master_Guard (G);
                           Emit_Default_Init_Array_Loop (Ctx, To_String (Data_Ptr), To_String (Tot64), BTI.Elem_Type, ETI);
                           End_Alloc_Master_Guard (G);
                        end;
                     else
                        Emit_Default_Init_Array_Loop (Ctx, To_String (Data_Ptr), To_String (Tot64), BTI.Elem_Type, ETI);
                     end if;
                  end if;
               end;
            end if;
            Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Img (Target_Arr_Desc_Size (Ctx)), "ptr", Desc_Ptr);
            Emit_Store_Arr_Desc (Ctx, To_String (Desc_Ptr), To_String (Data_Ptr), Firsts, Lasts, ND);
            if Is_Void_Tree (Des_T) or else KIND (Des_T) /= DN_CONSTRAINED_ARRAY then
               Emit_Discriminant_Check (Ctx, To_String (Desc_Ptr), ET, Is_Access => True);
            end if;
            Res.Kind     := EK_Scalar;
            Res.Reg      := Desc_Ptr;
            Res.Pir_Type := To_Unbounded_String ("ptr");
            Res.Ada_Type := ET;
            Res.Align    := Target_Ptr_Align (Ctx);
            return Res;
         end;
      end if;

      declare
         DTI : constant Type_Info := Get_Type_Info (Ctx, Alloc_T);
      begin
         if (K = DN_SUBTYPE_ALLOCATOR or else K = DN_QUALIFIED_ALLOCATOR)
           and then DTI.Kind = TK_Constrained_Array
           and then DTI.Is_Dynamic
         then
            -- Dynamic constrained array allocator (`new ARR` or `new ARR'(...)` where ARR has dynamic bounds)
            declare
               ETI    : constant Type_Info := Get_Type_Info (Ctx, DTI.Elem_Type);
               EAl    : constant Natural := Elem_Storage_Align (Ctx, ETI);
               ESz    : constant Natural := Elem_Storage_Size (Ctx, ETI);
               ND     : constant Natural := Max_Nat (1, Min_Nat (DTI.NDims, Max_Array_Dims));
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
                  Emit_Acc_Alloc (To_String (AlB), Ptr_R, Align => EAl);
                  if Alloc_Type_Contains_Task (Ctx, DTI.Elem_Type) then
                     declare
                        G : Alloc_Master_Guard;
                     begin
                        Begin_Alloc_Master_Guard (G);
                        Emit_Default_Init_Array_Loop (Ctx, To_String (Ptr_R), To_String (Tot64), DTI.Elem_Type, ETI);
                        End_Alloc_Master_Guard (G);
                     end;
                  else
                     Emit_Default_Init_Array_Loop (Ctx, To_String (Ptr_R), To_String (Tot64), DTI.Elem_Type, ETI);
                  end if;
               else
                  Emit_Acc_Alloc (To_String (AlB), Ptr_R, Align => EAl);
               end if;
            end;
         else
         if DTI.Kind = TK_Constrained_Array then
            declare
               ND_S : constant Natural := Max_Nat (1, Min_Nat (DTI.NDims, Max_Array_Dims));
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
               ND_U   : Natural;
               AF, AL : Str_Array_4;
               DesTI  : constant Type_Info := Get_Type_Info (Ctx, Des_T);
            begin
               if Src.NDims > 0 then
                  ND_U := Max_Nat (1, Min_Nat (Src.NDims, Max_Array_Dims));
               else
                  ND_U := Max_Nat (1, Min_Nat (DTI.NDims, Max_Array_Dims));
               end if;
               for D_I in 1 .. ND_U loop
                  Get_Array_Dim_Bounds (Ctx, Src, D_I, AF (D_I), AL (D_I));
               end loop;
               Check_Alloc_Arr_Des_Bounds (AF, AL, ND_U);
               if DesTI.Kind = TK_Constrained_Array and then DesTI.Is_Dynamic then
                  declare
                     ETI_D : constant Type_Info := Get_Type_Info (Ctx, DesTI.Elem_Type);
                     EAl_D : constant Natural := Elem_Storage_Align (Ctx, ETI_D);
                     ESz_D : constant Natural := Elem_Storage_Size (Ctx, ETI_D);
                     Tot_D, Byt_D : Unbounded_String;
                  begin
                     Emit_Array_Byte_Size_I64 (Ctx, AF, AL, ND_U, ESz_D, Tot_D, Byt_D, Is_Bit_Packed => DesTI.Is_Bit_Packed);
                     Emit_Acc_Alloc (Emit_Clamp_Alloc_Size_I64 (Ctx, To_String (Byt_D), EAl_D, "qa2"), Ptr_R, Align => EAl_D);
                  end;
               else
                  Emit_Acc_Alloc (Img (Max_Nat (1, DesTI.Byte_Size)), Ptr_R, Align => DesTI.Align);
               end if;
               Emit_Copy_Composite (Ctx, To_String (Ptr_R), Src, Des_T, No_Alias => True);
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
                     Emit_Acc_Alloc (Img (Max_Nat (1, DTI.Byte_Size)), Ptr_R);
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
                     Sz_B     : constant Natural := Max_Nat (1, DTI.Byte_Size);
                     Al_B     : constant Natural := Max_Nat (1, DTI.Align);
                     Use_Pool : constant Boolean := Resolve_Storage_Pool_Info (Ctx, ET).Found;
                     Big_Q    : Boolean := False;
                     Tmp_P    : Unbounded_String;
                     SS_Mk    : Unbounded_String;
                  begin
                     if Use_Pool then
                        Emit_Temp_Buffer_Begin (Ctx, Img (Sz_B), Al_B, Sz_B, Tmp_P, SS_Mk, Big_Q);
                        Emit_Init_Composite (Ctx, To_String (Tmp_P), Alloc_T, Init_E, Exact_Bounds => True, No_Alias => True);
                        Emit_Discriminant_Check (Ctx, To_String (Tmp_P), Alloc_T);
                        Emit_Discriminant_Check (Ctx, To_String (Tmp_P), Des_T);
                        Emit_Acc_Alloc (Img (Sz_B), Ptr_R, Align => Al_B);
                        Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr_R) & ", " & To_String (Tmp_P) & ", " & Img (Sz_B) & ", align " & Img (Al_B));
                        Emit_Temp_Buffer_End (Ctx, To_String (SS_Mk), Big_Q);
                     else
                        Emit_Acc_Alloc (Img (Sz_B), Ptr_R, Align => Al_B);
                        Emit_Init_Composite (Ctx, To_String (Ptr_R), Alloc_T, Init_E, Exact_Bounds => True, No_Alias => True);
                        Emit_Discriminant_Check (Ctx, To_String (Ptr_R), Alloc_T);
                        Emit_Discriminant_Check (Ctx, To_String (Ptr_R), Des_T);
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
                  Emit_Acc_Alloc (Img (Max_Nat (1, DTI.Byte_Size)), Ptr_R);
                  Emit_Inst (Ctx.E, "store.ptr " & To_String (TH) & ", " & To_String (Ptr_R) & ", align " & Al_Ptr (Ctx));
                  End_Alloc_Master_Guard (G);
               end;
            else
               declare
                  Has_Tasks : constant Boolean := Alloc_Type_Contains_Task (Ctx, Alloc_T);
                  G         : Alloc_Master_Guard;
                  Sz_S      : constant Natural := Max_Nat (1, DTI.Byte_Size);
                  Al_S      : constant Natural := Max_Nat (1, DTI.Align);
                  Use_Tmp   : constant Boolean :=
                    DTI.Kind = TK_Record and then (Has_Tasks or else Resolve_Storage_Pool_Info (Ctx, ET).Found);
                  Use_SS    : Boolean := False;
                  Init_P    : Unbounded_String;
                  SS_Mk     : Unbounded_String;
                  SBA_Done  : Boolean := False;
               begin
                  if DTI.Kind = TK_Record and then not Use_Tmp then
                     Cg_Expr_Composite.Try_Emit_Single_Block_Rec_Alloc (Ctx, Alloc_T, Ptr_R, SBA_Done);
                  end if;
                  if SBA_Done then
                     Emit_Discriminant_Check (Ctx, To_String (Ptr_R), ET, Is_Access => True);
                  else
                     if Use_Tmp then
                        Emit_Temp_Buffer_Begin (Ctx, Img (Sz_S), Al_S, Sz_S, Init_P, SS_Mk, Use_SS);
                     else
                        Emit_Acc_Alloc (Img (Sz_S), Ptr_R, Align => Al_S);
                        Init_P := Ptr_R;
                     end if;
                     if Has_Tasks then
                        Begin_Alloc_Master_Guard (G);
                     end if;
                     Emit_Default_Init (Ctx, To_String (Init_P), Alloc_T, Activate_Tasks => False);
                     Emit_Discriminant_Check (Ctx, To_String (Init_P), ET, Is_Access => True);
                     if Use_Tmp then
                        Emit_Acc_Alloc (Img (Sz_S), Ptr_R, Align => Al_S);
                        Emit_Inst (Ctx.E, "memcpy " & To_String (Ptr_R) & ", " & To_String (Init_P) & ", " & Img (Sz_S) & ", align " & Img (Al_S));
                        Emit_Temp_Buffer_End (Ctx, To_String (SS_Mk), Use_SS);
                     end if;
                     if Has_Tasks then
                        End_Alloc_Master_Guard (G);
                     end if;
                  end if;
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
      Res.Align    := Target_Ptr_Align (Ctx);
      return Res;
   end Emit_Allocator_Expr;

end Cg_Expr_Alloc;
