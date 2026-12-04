-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 9 concurrency code generation: tasks, task bodies,
-- protected types/objects, protected operations, barriers, entries,
-- accept, select (selective accept, timed, conditional, async then-abort),
-- requeue (with/without abort), delay/delay until, and abort.

with A95_Containers.Hashed_Maps;
with A95_Containers.Vectors;
with Ada.Strings.Fixed;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;
with Asis; use Asis;
with Asis.Store; use Asis.Store;
with A95_Sem; use A95_Sem;
with A95_Sem.Types; use A95_Sem.Types;
with A95_Univ; use type A95_Univ.Static_Val_Kind;
with A95_CG_Expr; use A95_CG_Expr;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Call;
with A95_CG_Expr.Composite;
with A95_CG_Stmt.Decls;
with Pir_Emit; use Pir_Emit;

package body A95_CG_Stmt.Conc is

   -- Active `accept` statement stack for task `requeue` (RM 9.5.4)
   type Accept_Ctx_Rec is record
      Self_Reg      : Unbounded_String;
      Call_Reg      : Unbounded_String;
      Exit_Lbl      : Unbounded_String;
      Cleanup_Depth : Natural := 0;
   end record;
   package Accept_Ctx_Vecs is new A95_Containers.Vectors (Natural, Accept_Ctx_Rec);
   Accept_Ctx_Stack : Accept_Ctx_Vecs.Vector;

   -- Dynamic entry family metadata (RM 9.5.2(20): bounds frozen at task decl elaboration)
   type Dyn_Entry_Rec is record
      Is_Dyn_Bounds : Boolean := False;
      Has_Dyn_Base  : Boolean := False;
      Lo_Sym        : Unbounded_String;
      Hi_Sym        : Unbounded_String;
      Base_Sym      : Unbounded_String;
   end record;
   package Dyn_Entry_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Dyn_Entry_Rec,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");
   Dyn_Entry_Map : Dyn_Entry_Maps.Map;

   type Dyn_Task_Rec is record
      NE_Sym    : Unbounded_String;
      Elab_Done : Boolean := False;
   end record;
   package Dyn_Task_Maps is new A95_Containers.Hashed_Maps
     (Key_Type        => Node_Id,
      Element_Type    => Dyn_Task_Rec,
      Hash            => A95_Ids.Hash,
      Equivalent_Keys => "=");
   Dyn_Task_Map : Dyn_Task_Maps.Map;

   -- Local task type Access-Before-Elaboration (ABE) flag symbols (RM 3.11(14), 9.2(4))
   Task_Elab_Flags       : Node_Str_Maps.Map;
   -- Frame-local i8 alloca ABE flags for task types declared inside a task body
   -- (avoids data races across concurrent activations of the enclosing task type).
   Task_Local_Elab_Flags : Node_Str_Maps.Map;

   Prot_Elab_Done : A95_CG_State.Node_Sets.Set;

   -- RM 7.6.1(11), 9.3(5): Finalizing a master MUST wait for all dependent tasks to
   -- terminate BEFORE finalizing local controlled/protected objects and releasing SS.
   -- Emit_Block_Body pushes CK_Master then CK_Fin_List/Col_Fin/CK_SS_Mark; move the
   -- current scope's CK_Master above its paired CK_Fin_List(s) and CK_SS_Mark so
   -- LIFO unwind executes @__ada_master_leave FIRST.
   procedure Ensure_Master_Runs_First_On_Unwind (Ctx : A95_CG_State.Context) is
      M_Idx : Integer := -1;
      Top   : Integer;
      MEnt  : Cleanup_Entry;
   begin
      if Length (Ctx.Cur_Master_Reg) = 0 or else Cleanup_Vecs.Is_Empty (Ctx.Cleanups) then
         return;
      end if;
      for I in reverse 0 .. Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) - 1 loop
         if Cleanup_Vecs.Element (Ctx.Cleanups, I).Kind = CK_Master
           and then Cleanup_Vecs.Element (Ctx.Cleanups, I).Reg = Ctx.Cur_Master_Reg
         then
            M_Idx := I;
            exit;
         end if;
      end loop;
      if M_Idx >= 0 then
         Top := M_Idx;
         while Top + 1 <= Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) - 1 loop
            declare
               Next_E : constant Cleanup_Entry := Cleanup_Vecs.Element (Ctx.Cleanups, Top + 1);
            begin
               if Next_E.Kind = CK_SS_Mark then
                  Top := Top + 1;
               elsif Next_E.Kind = CK_Fin_List then
                  declare
                     R : constant String := To_String (Next_E.Reg);
                  begin
                     exit when R'Length >= 7 and then R (R'First .. R'First + 6) = "__elab:";
                     Top := Top + 1;
                  end;
               else
                  exit;
               end if;
            end;
         end loop;
         if Top > M_Idx then
            MEnt := Cleanup_Vecs.Element (Ctx.Cleanups, M_Idx);
            Cleanup_Vecs.Delete (Ctx.Cleanups, M_Idx);
            if Top <= Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) - 1 then
               Cleanup_Vecs.Insert (Ctx.Cleanups, Before => Top, Item => MEnt);
            else
               Cleanup_Vecs.Append (Ctx.Cleanups, MEnt);
            end if;
         end if;
      end if;
   end Ensure_Master_Runs_First_On_Unwind;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function Is_Monotonic_Time_Type (Ada_T : Node_Id) return Boolean is
      BT : Node_Id := Nil_Node_Id;
      T  : Node_Id := Ada_T;
   begin
      if Node_Valid (Ada_T) then
         BT := Base_Type_Decl (Ada_T);
      end if;
      if Node_Valid (BT) then
         T := BT;
      end if;
      if not Node_Valid (T) then
         return False;
      end if;
      declare
         U : constant Unit_Id := Get_Node (T).Unit;
      begin
         if Unit_Valid (U) then
            declare
               UName : constant String := To_Lower (To_String (Get_Unit (U).Full_Name));
            begin
               return Ada.Strings.Fixed.Index (UName, "real_time") > 0;
            end;
         end if;
      end;
      return False;
   end Is_Monotonic_Time_Type;

   function Emit_Delay_Until_Rel_Ns (Ctx : A95_CG_State.Context; Expr : Node_Id) return String is
      AbsV  : constant Expr_Val := Emit_Expr (Ctx, Expr);
      Abs64 : constant String :=
        Emit_Widen_To_I64 (Ctx, To_String (AbsV.Reg), To_String (AbsV.Pir_Type), False);
      Clk   : constant String :=
        A95_Containers.Sel_Str (Is_Monotonic_Time_Type (AbsV.Ada_Type), "@__ada_mono_clock_ns", "@__ada_clock_ns");
      NowR  : Unbounded_String;
      Diff  : constant String := Next_Reg (Ctx.E, "du_rel");
   begin
      Emit_Call_Or_Invoke (Ctx, Clk, "", "i64", NowR, Nounwind => True);
      Emit_Inst (Ctx.E, Diff & " = sub.i64 " & Abs64 & ", " & To_String (NowR));
      return Diff;
   end Emit_Delay_Until_Rel_Ns;

   function Has_Known_Discriminants (Decl : Node_Id) return Boolean is
   begin
      return Node_Valid (Decl)
        and then Node_Valid (Get_Node (Decl).C1)
        and then Get_Node (Get_Node (Decl).C1).Def_Kind = A_Known_Discriminant_Part
        and then List_Length (Get_Node (Get_Node (Decl).C1).L1) > 0;
   end Has_Known_Discriminants;

   function Find_Disc_Constraint (Obj_Type : Node_Id) return Node_Id is
      Cur : Node_Id := Obj_Type;
   begin
      for Step in 1 .. 8 loop
         exit when not Node_Valid (Cur);
         declare
            CR : constant Node_Rec := Get_Node (Cur);
         begin
            if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication then
               if Node_Valid (CR.C2) and then Get_Node (CR.C2).Constraint_Kind = A_Discriminant_Constraint then
                  return CR.C2;
               end if;
               if Node_Valid (CR.C1) and then Node_Valid (Get_Node (CR.C1).Sem_Def) then
                  Cur := Decl_Of_Def_Name (Get_Node (CR.C1).Sem_Def);
               else
                  Cur := Nil_Node_Id;
               end if;
            elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration then
               if Node_Valid (CR.C2) and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication then
                  if Node_Valid (Get_Node (CR.C2).C2)
                    and then Get_Node (Get_Node (CR.C2).C2).Constraint_Kind = A_Discriminant_Constraint
                  then
                     return Get_Node (CR.C2).C2;
                  end if;
                  if Node_Valid (Get_Node (CR.C2).C1)
                    and then Node_Valid (Get_Node (Get_Node (CR.C2).C1).Sem_Def)
                  then
                     Cur := Decl_Of_Def_Name (Get_Node (Get_Node (CR.C2).C1).Sem_Def);
                  else
                     Cur := Nil_Node_Id;
                  end if;
               else
                  return Nil_Node_Id;
               end if;
            else
               return Nil_Node_Id;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Disc_Constraint;

   type Disc_Slot_Rec is record
      Def_Node  : Node_Id := Nil_Node_Id;
      Disc_Type : Node_Id := Nil_Node_Id;
      Default_E : Node_Id := Nil_Node_Id;
      Byte_Off  : Natural := 0;
   end record;
   package Disc_Slot_Vecs is new A95_Containers.Vectors (Positive, Disc_Slot_Rec);

   procedure Collect_Disc_Slots
     (Ctx        : A95_CG_State.Context;
      Type_Decl  : Node_Id;
      Use_Fields : Boolean;
      Slots      : out Disc_Slot_Vecs.Vector;
      Tot_Size   : out Natural)
   is
      Off : Natural := 0;
   begin
      Disc_Slot_Vecs.Clear (Slots);
      Tot_Size := 0;
      if not Has_Known_Discriminants (Type_Decl) then
         return;
      end if;
      declare
         Discs : constant List_Slice := Get_Node (Get_Node (Type_Decl).C1).L1;
      begin
         for I in 1 .. List_Length (Discs) loop
            declare
               DS   : constant Node_Id := List_Item (Discs, I);
               DSR  : constant Node_Rec := Get_Node (DS);
               DT   : Node_Id := DSR.Sem_Type;
            begin
               if not Node_Valid (DT) and then Node_Valid (DSR.C1) then
                  DT := Get_Node (DSR.C1).Sem_Type;
                  if not Node_Valid (DT) and then Node_Valid (Get_Node (DSR.C1).Sem_Def) then
                     DT := Decl_Of_Def_Name (Get_Node (DSR.C1).Sem_Def);
                  end if;
               end if;
               declare
                  DTI  : constant Type_Info := Get_Type_Info (Ctx, DT);
                  DSz  : Natural;
                  DAln : Natural;
               begin
                  if DSR.Trait_Kind = An_Access_Definition_Trait then
                     DSz  := 8;
                     DAln := 8;
                  else
                     DSz  := Natural'Max (1, Elem_Storage_Size (DTI));
                     DAln := Natural'Max (1, Elem_Storage_Align (DTI));
                  end if;
                  for J in 1 .. List_Length (DSR.L1) loop
                     declare
                        DN   : constant Node_Id := List_Item (DSR.L1, J);
                        BOff : Natural;
                        Key  : constant Unsigned_64 := Make_Pair_Key (Type_Decl, DN);
                     begin
                        if Use_Fields and then Field_Maps.Contains (Ctx.Fields, Key) then
                           BOff := Field_Maps.Element (Ctx.Fields, Key).Byte_Offset;
                        else
                           if DAln > 1 and then (Off mod DAln) /= 0 then
                              Off := Off + (DAln - (Off mod DAln));
                           end if;
                           BOff := Off;
                           Off  := Off + DSz;
                        end if;
                        Disc_Slot_Vecs.Append (Slots, (Def_Node => DN, Disc_Type => DT, Default_E => DSR.C2, Byte_Off => BOff));
                     end;
                  end loop;
               end;
            end;
         end loop;
      end;
      Tot_Size := Off;
   end Collect_Disc_Slots;

   procedure Emit_Store_Disc_Values
     (Ctx       : A95_CG_State.Context;
      Base_Ptr  : String;
      Obj_Type  : Node_Id;
      Slots     : Disc_Slot_Vecs.Vector)
   is
      Constr : constant Node_Id := Find_Disc_Constraint (Obj_Type);

      procedure Store_One (Slot : Disc_Slot_Rec; Expr_N : Node_Id) is
         DTI  : constant Type_Info := Get_Type_Info (Ctx, Slot.Disc_Type);
         DPir : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
         DAln : constant Natural := Natural'Max (1, Elem_Storage_Align (DTI));
         EV   : constant Expr_Val := Emit_Expr (Ctx, Expr_N, Slot.Disc_Type);
         Val  : constant String :=
           Emit_Typed_Scalar_Convert
             (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
              Slot.Disc_Type, DPir, Check_Range => Ctx.Enable_Checks);
         DP   : constant String := Next_Reg (Ctx.E, "dsst");
      begin
         if Slot.Byte_Off = 0 then
            Emit_Inst (Ctx.E, "store." & DPir & " " & Val & ", " & Base_Ptr & ", align " & Img (DAln));
         else
            Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & Base_Ptr & ", " & Img (Slot.Byte_Off));
            Emit_Inst (Ctx.E, "store." & DPir & " " & Val & ", " & DP & ", align " & Img (DAln));
         end if;
      end Store_One;
   begin
      -- 1. Evaluate defaults ONLY when no explicit discriminant constraint is given (RM 3.7.1)
      if not Node_Valid (Constr) then
         for K in 1 .. Natural (Disc_Slot_Vecs.Length (Slots)) loop
            declare
               S : constant Disc_Slot_Rec := Disc_Slot_Vecs.Element (Slots, K);
            begin
               if Node_Valid (S.Default_E) then
                  Store_One (S, S.Default_E);
               end if;
            end;
         end loop;
      end if;

      -- 2. Override with explicit discriminant constraint expressions if present
      if Node_Valid (Constr) then
         declare
            Assocs  : constant List_Slice := Get_Node (Constr).L1;
            Pos_Idx : Positive := 1;
         begin
            for I in 1 .. List_Length (Assocs) loop
               declare
                  A  : constant Node_Id := List_Item (Assocs, I);
                  AR : constant Node_Rec := Get_Node (A);
               begin
                  if AR.Elem_Kind = An_Association and then List_Length (AR.L1) > 0 then
                     for S in 1 .. List_Length (AR.L1) loop
                        declare
                           Sel_Nm : constant String := To_Lower (Name_Text (Get_Node (List_Item (AR.L1, S)).Name));
                        begin
                           for K in 1 .. Natural (Disc_Slot_Vecs.Length (Slots)) loop
                              if To_Lower (Name_Text (Get_Node (Disc_Slot_Vecs.Element (Slots, K).Def_Node).Name)) = Sel_Nm then
                                 Store_One (Disc_Slot_Vecs.Element (Slots, K), AR.C2);
                                 exit;
                              end if;
                           end loop;
                        end;
                     end loop;
                  else
                     declare
                        Expr_N : Node_Id := A;
                     begin
                        if AR.Elem_Kind = An_Association then
                           Expr_N := AR.C2;
                        end if;
                        if Pos_Idx <= Natural (Disc_Slot_Vecs.Length (Slots)) then
                           Store_One (Disc_Slot_Vecs.Element (Slots, Pos_Idx), Expr_N);
                           Pos_Idx := Pos_Idx + 1;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;
   end Emit_Store_Disc_Values;

   procedure Bind_Disc_Slots
     (Ctx      : A95_CG_State.Context;
      Base_Ptr : String;
      Slots    : Disc_Slot_Vecs.Vector)
   is
   begin
      for K in 1 .. Natural (Disc_Slot_Vecs.Length (Slots)) loop
         declare
            S   : constant Disc_Slot_Rec := Disc_Slot_Vecs.Element (Slots, K);
            DTI : constant Type_Info := Get_Type_Info (Ctx, S.Disc_Type);
            Aln : constant Natural := Natural'Max (1, DTI.Align);
            DP  : constant String := Next_Reg (Ctx.E, "disc_p");
            VI  : Var_Info;
         begin
            Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & Base_Ptr & ", " & Img (S.Byte_Off));
            VI.Kind       := VK_Param_Ptr;
            VI.Pir_Name   := To_Unbounded_String (DP);
            if DTI.Kind = TK_Scalar then
               VI.Pir_Type := DTI.Pir_Type;
            else
               VI.Pir_Type := To_Unbounded_String ("ptr");
            end if;
            VI.Ada_Type   := S.Disc_Type;
            VI.Align      := Aln;
            VI.Owner_Subp := Ctx.Cur_Subp_Node;
            Store_In_Capture_Frame (Ctx, S.Def_Node, Nil_Node_Id, VI);
            Var_Maps.Include (Ctx.Vars, S.Def_Node, VI);
         end;
      end loop;
   end Bind_Disc_Slots;

   procedure Load_Prot_Enclosing_SL (Ctx : A95_CG_State.Context; Prot_Reg : String) is
      SLP : constant String := Next_Reg (Ctx.E, "pslp");
      SLV : constant String := Next_Reg (Ctx.E, "pslv");
   begin
      Emit_Inst (Ctx.E, SLP & " = ptr_add.i64 " & Prot_Reg & ", 8");
      Emit_Inst (Ctx.E, SLV & " = load.ptr " & SLP & ", align 8");
      Ctx.Cur_SL_Reg := To_Unbounded_String (SLV);
   end Load_Prot_Enclosing_SL;

   procedure Bind_Entry_Family_Index
     (Ctx       : A95_CG_State.Context;
      Index_Spc : Node_Id;
      EI        : Entry_CG_Info;
      Slot_Reg  : String)
   is
      DN    : constant Node_Id := First_Def_Name (Index_Spc);
      Idx_T : Node_Id := Nil_Node_Id;
   begin
      if Node_Valid (DN) and then Node_Valid (Get_Node (DN).Sem_Type) then
         Idx_T := Get_Node (DN).Sem_Type;
      elsif Node_Valid (Get_Node (Index_Spc).Sem_Type) then
         Idx_T := Get_Node (Index_Spc).Sem_Type;
      end if;
      declare
         TI    : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
         PTy   : constant String := A95_Containers.Sel_Str (Length (TI.Pir_Type) > 0, To_String (TI.Pir_Type), "i32");
         Aln   : constant Natural := Natural'Max (1, TI.Align);
         S64   : constant String := Next_Reg (Ctx.E, "efis");
         Off64 : constant String := Next_Reg (Ctx.E, "efio");
         Lo64  : constant String := Emit_Int_Const (Ctx, EI.Fam_Lo, "i64", "efil");
         Val64 : constant String := Next_Reg (Ctx.E, "efiv");
         Loc   : constant String := Next_Reg (Ctx.E, "efiloc");
         VI    : Var_Info;
      begin
         Emit_Inst (Ctx.E, S64 & " = sext.i64 " & Slot_Reg);
         Emit_Inst (Ctx.E, Off64 & " = sub.i64 " & S64 & ", " & Img (EI.Base_Idx));
         Emit_Inst (Ctx.E, Val64 & " = add.i64 " & Off64 & ", " & Lo64);
         declare
            Val : constant String := Emit_Int_Convert (Ctx, Val64, "i64", PTy, TI.Is_Unsigned);
         begin
            Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PTy & ", align " & Img (Aln));
            Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & Loc & ", align " & Img (Aln));
         end;
         VI.Kind       := VK_Local_Alloca;
         VI.Pir_Name   := To_Unbounded_String (Loc);
         VI.Pir_Type   := To_Unbounded_String (PTy);
         VI.Ada_Type   := Idx_T;
         VI.Align      := Aln;
         VI.Owner_Subp := Ctx.Cur_Subp_Node;
         if Node_Valid (DN) then
            Var_Maps.Include (Ctx.Vars, DN, VI);
         end if;
         Var_Maps.Include (Ctx.Vars, Index_Spc, VI);
      end;
   end Bind_Entry_Family_Index;

   procedure Try_Static_I64
     (Ctx : A95_CG_State.Context;
      N   : Node_Id;
      Val : out Integer_64;
      Ok  : out Boolean)
   is
   begin
      Val := 0;
      Ok  := False;
      if Node_Valid (N) and then Has_Sem (N) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, N);
         begin
            if SI.Has_Static_Val then
               if SI.Static_Val.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val) then
                  Val := A95_Univ.To_I64 (SI.Static_Val.Int_Val);
                  Ok  := True;
                  return;
               elsif SI.Static_Val.Kind = A95_Univ.SV_Enum then
                  Val := SI.Static_Val.Enum_Pos;
                  Ok  := True;
                  return;
               end if;
            end if;
         end;
      end if;
   end Try_Static_I64;

   function Static_I64 (Ctx : A95_CG_State.Context; N : Node_Id; Default : Integer_64 := 0) return Integer_64 is
      V  : Integer_64 := 0;
      Ok : Boolean := False;
   begin
      Try_Static_I64 (Ctx, N, V, Ok);
      if Ok then
         return V;
      end if;
      return Default;
   end Static_I64;

   function Task_Def_Of (Decl : Node_Id) return Node_Id is
      Rec : constant Node_Rec := Get_Node (Decl);
   begin
      if Node_Valid (Rec.C2) and then Get_Node (Rec.C2).Def_Kind = A_Task_Definition then
         return Rec.C2;
      elsif Node_Valid (Rec.C1) and then Get_Node (Rec.C1).Def_Kind = A_Task_Definition then
         return Rec.C1;
      end if;
      return Nil_Node_Id;
   end Task_Def_Of;

   function Prot_Def_Of (Decl : Node_Id) return Node_Id is
      Rec : constant Node_Rec := Get_Node (Decl);
   begin
      if Node_Valid (Rec.C2) and then Get_Node (Rec.C2).Def_Kind = A_Protected_Definition then
         return Rec.C2;
      elsif Node_Valid (Rec.C1) and then Get_Node (Rec.C1).Def_Kind = A_Protected_Definition then
         return Rec.C1;
      end if;
      return Nil_Node_Id;
   end Prot_Def_Of;

   function Resolve_Task_Decl (N : Node_Id) return Node_Id is
      Cur : Node_Id := N;
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      if Get_Node (Cur).Elem_Kind = A_Defining_Name then
         Cur := Decl_Of_Def_Name (Cur);
      end if;
      if Get_Node (Cur).Decl_Kind = A_Single_Task_Declaration
        or else Get_Node (Cur).Decl_Kind = A_Task_Type_Declaration
      then
         return Cur;
      end if;
      -- Unwind subtypes, private completions, and derived task types (RM 3.4, 9.1)
      declare
         RT : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Cur));
      begin
         if Node_Valid (RT)
           and then (Get_Node (RT).Decl_Kind = A_Task_Type_Declaration or else Get_Node (RT).Decl_Kind = A_Single_Task_Declaration)
         then
            return RT;
         end if;
      end;
      -- Fallback explicit walk over derived type definitions
      for Step in 1 .. 16 loop
         Cur := Full_Type_Decl (Cur);
         exit when not Node_Valid (Cur);
         if (Get_Node (Cur).Decl_Kind = A_Task_Type_Declaration or else Get_Node (Cur).Decl_Kind = A_Single_Task_Declaration) then
            return Cur;
         end if;
         declare
            TDef : constant Node_Id := Get_Node (Cur).C2;
         begin
            if Node_Valid (TDef)
              and then Get_Node (TDef).Def_Kind = A_Type_Definition
              and then Get_Node (TDef).Type_Kind = A_Derived_Type_Definition
              and then Node_Valid (Get_Node (TDef).C1)
            then
               declare
                  PInd : constant Node_Id := Get_Node (TDef).C1;
                  Mark : Node_Id := PInd;
                  Nxt  : Node_Id := Nil_Node_Id;
               begin
                  if Get_Node (PInd).Def_Kind = A_Subtype_Indication then
                     Mark := Get_Node (PInd).C1;
                  end if;
                  if Node_Valid (Mark) then
                     if Node_Valid (Get_Node (Mark).Sem_Type) then
                        Nxt := Get_Node (Mark).Sem_Type;
                     elsif Node_Valid (Get_Node (Mark).Sem_Def) then
                        Nxt := Decl_Of_Def_Name (Get_Node (Mark).Sem_Def);
                     elsif Node_Valid (Get_Node (Mark).Sem_Decl) then
                        Nxt := Get_Node (Mark).Sem_Decl;
                     end if;
                  end if;
                  exit when not Node_Valid (Nxt) or else Nxt = Cur;
                  Cur := Nxt;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return Cur;
   end Resolve_Task_Decl;

   function Resolve_Prot_Decl (N : Node_Id) return Node_Id is
      Cur : Node_Id := N;
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      if Get_Node (Cur).Elem_Kind = A_Defining_Name then
         Cur := Decl_Of_Def_Name (Cur);
      end if;
      if Get_Node (Cur).Decl_Kind = A_Single_Protected_Declaration
        or else Get_Node (Cur).Decl_Kind = A_Protected_Type_Declaration
      then
         return Cur;
      end if;
      -- Unwind subtypes, private completions, and derived protected types (RM 3.4, 9.4)
      declare
         RT : constant Node_Id := Full_Type_Decl (Root_Type_Decl (Cur));
      begin
         if Node_Valid (RT)
           and then (Get_Node (RT).Decl_Kind = A_Protected_Type_Declaration or else Get_Node (RT).Decl_Kind = A_Single_Protected_Declaration)
         then
            return RT;
         end if;
      end;
      for Step in 1 .. 16 loop
         Cur := Full_Type_Decl (Cur);
         exit when not Node_Valid (Cur);
         if (Get_Node (Cur).Decl_Kind = A_Protected_Type_Declaration or else Get_Node (Cur).Decl_Kind = A_Single_Protected_Declaration) then
            return Cur;
         end if;
         declare
            TDef : constant Node_Id := Get_Node (Cur).C2;
         begin
            if Node_Valid (TDef)
              and then Get_Node (TDef).Def_Kind = A_Type_Definition
              and then Get_Node (TDef).Type_Kind = A_Derived_Type_Definition
              and then Node_Valid (Get_Node (TDef).C1)
            then
               declare
                  PInd : constant Node_Id := Get_Node (TDef).C1;
                  Mark : Node_Id := PInd;
                  Nxt  : Node_Id := Nil_Node_Id;
               begin
                  if Get_Node (PInd).Def_Kind = A_Subtype_Indication then
                     Mark := Get_Node (PInd).C1;
                  end if;
                  if Node_Valid (Mark) then
                     if Node_Valid (Get_Node (Mark).Sem_Type) then
                        Nxt := Get_Node (Mark).Sem_Type;
                     elsif Node_Valid (Get_Node (Mark).Sem_Def) then
                        Nxt := Decl_Of_Def_Name (Get_Node (Mark).Sem_Def);
                     elsif Node_Valid (Get_Node (Mark).Sem_Decl) then
                        Nxt := Get_Node (Mark).Sem_Decl;
                     end if;
                  end if;
                  exit when not Node_Valid (Nxt) or else Nxt = Cur;
                  Cur := Nxt;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return Cur;
   end Resolve_Prot_Decl;

   procedure Find_Entry_Info
     (Ctx   : A95_CG_State.Context;
      N     : Node_Id;
      Info  : out Entry_CG_Info;
      Found : out Boolean)
   is
      Empty : Entry_CG_Info;
      Cur   : constant Node_Id := N;
   begin
      Info  := Empty;
      Found := False;
      if not Node_Valid (Cur) then
         return;
      end if;
      if Entry_CG_Maps.Contains (Ctx.Entries, Cur) then
         Found := True;
         Info  := Entry_CG_Maps.Element (Ctx.Entries, Cur);
         return;
      end if;
      declare
         Rec : constant Node_Rec := Get_Node (Cur);
      begin
         if Node_Valid (Rec.Sem_Decl) and then Entry_CG_Maps.Contains (Ctx.Entries, Rec.Sem_Decl) then
            Found := True;
            Info  := Entry_CG_Maps.Element (Ctx.Entries, Rec.Sem_Decl);
            return;
         end if;
         if Node_Valid (Rec.Sem_Def) then
            if Entry_CG_Maps.Contains (Ctx.Entries, Rec.Sem_Def) then
               Found := True;
               Info  := Entry_CG_Maps.Element (Ctx.Entries, Rec.Sem_Def);
               return;
            end if;
            declare
               D : constant Node_Id := Decl_Of_Def_Name (Rec.Sem_Def);
            begin
               if Node_Valid (D) and then Entry_CG_Maps.Contains (Ctx.Entries, D) then
                  Found := True;
                  Info  := Entry_CG_Maps.Element (Ctx.Entries, D);
                  return;
               end if;
            end;
         end if;
         if Rec.Elem_Kind = A_Defining_Name then
            declare
               D : constant Node_Id := Decl_Of_Def_Name (Cur);
            begin
               if Node_Valid (D) and then Entry_CG_Maps.Contains (Ctx.Entries, D) then
                  Found := True;
                  Info  := Entry_CG_Maps.Element (Ctx.Entries, D);
                  return;
               end if;
            end;
         end if;
      end;
   end Find_Entry_Info;

   -- Build PIR struct type for an entry's parameter packet
   procedure Build_Entry_Packet_Type
     (Ctx        : A95_CG_State.Context;
      Entry_Decl : Node_Id;
      Pkt_Sym    : out Unbounded_String;
      Has_Params : out Boolean)
   is
      ERec   : constant Node_Rec := Get_Node (Entry_Decl);
      Params : constant List_Slice := ERec.L2;
      Fields : Unbounded_String;
      Count  : Natural := 0;
   begin
      Has_Params := False;
      Pkt_Sym := Null_Unbounded_String;
      for I in 1 .. List_Length (Params) loop
         declare
            PS   : constant Node_Id := List_Item (Params, I);
            PRec : constant Node_Rec := Get_Node (PS);
            Mode : constant Mode_Kinds := PRec.Mode_Kind;
         begin
            for J in 1 .. List_Length (PRec.L1) loop
               declare
                  DN          : constant Node_Id := List_Item (PRec.L1, J);
                  PT          : constant Node_Id := Param_Ada_Type (PS, DN);
                  TI          : constant Type_Info := Get_Type_Info (Ctx, PT);
                  Is_Mut_Disc : constant Boolean :=
                    Is_Out_Or_InOut (Mode)
                    and then TI.Kind = TK_Record
                    and then Has_Defaulted_Discriminants (PT);
                  FTy         : Unbounded_String;
               begin
                  if Is_Out_Or_InOut (Mode) or else TI.Kind /= TK_Scalar then
                     FTy := To_Unbounded_String ("ptr");
                  else
                     FTy := TI.Pir_Type;
                     if Length (FTy) = 0 then
                        FTy := To_Unbounded_String ("i64");
                     end if;
                  end if;
                  if Count > 0 then
                     Append (Fields, ", ");
                  end if;
                  Append (Fields, FTy);
                  Count := Count + 1;
                  if Is_Mut_Disc then
                     Append (Fields, ", i8");
                     Count := Count + 1;
                  end if;
               end;
            end loop;
         end;
      end loop;

      if Count > 0 then
         Has_Params := True;
         Pkt_Sym := To_Unbounded_String (Mangle_Name (Ctx, Entry_Decl, "ada_epkt"));
         Add_Type_Decl (Ctx.E, "type " & To_String (Pkt_Sym) & " = { " & To_String (Fields) & " }");
      end if;
   end Build_Entry_Packet_Type;

   -- Compute static bounds of an entry family discrete subtype definition;
   -- Is_Static is False when either bound is dynamic (must be frozen at task decl elab).
   procedure Try_Get_Entry_Family_Bounds
     (Ctx       : A95_CG_State.Context;
      Fam_N     : Node_Id;
      Lo_Val    : out Integer_64;
      Hi_Val    : out Integer_64;
      Is_Static : out Boolean)
   is
      FRec : constant Node_Rec := Get_Node (Fam_N);
   begin
      Lo_Val    := 0;
      Hi_Val    := 0;
      Is_Static := False;
      -- RM 3.5(4), 9.5.2(20): A discrete subtype indication with an explicit range constraint
      -- (e.g. `ENUM_SUB range TERESA..LYNN` or `ET range DLB..E2`) must be evaluated at
      -- elaboration time so subtype range compatibility checks and dynamic bounds are enforced!
      if FRec.Disc_Range_Kind = A_Discrete_Subtype_Indication and then Node_Valid (FRec.C2) then
         return;
      end if;
      if Has_Sem (Fam_N) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Fam_N);
         begin
            if SI.Has_Static_Lo and then SI.Has_Static_Hi then
               if SI.Static_Lo.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val) then
                  Lo_Val := A95_Univ.To_I64 (SI.Static_Lo.Int_Val);
               elsif SI.Static_Lo.Kind = A95_Univ.SV_Enum then
                  Lo_Val := SI.Static_Lo.Enum_Pos;
               else
                  return;
               end if;
               if SI.Static_Hi.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Hi.Int_Val) then
                  Hi_Val := A95_Univ.To_I64 (SI.Static_Hi.Int_Val);
               elsif SI.Static_Hi.Kind = A95_Univ.SV_Enum then
                  Hi_Val := SI.Static_Hi.Enum_Pos;
               else
                  return;
               end if;
               Is_Static := True;
               return;
            end if;
         end;
      end if;
      if FRec.Disc_Range_Kind = A_Discrete_Simple_Expression_Range then
         declare
            Lo_Ok : Boolean := False;
            Hi_Ok : Boolean := False;
         begin
            Try_Static_I64 (Ctx, FRec.C1, Lo_Val, Lo_Ok);
            Try_Static_I64 (Ctx, FRec.C2, Hi_Val, Hi_Ok);
            if Lo_Ok and then Hi_Ok then
               Is_Static := True;
               return;
            end if;
            Lo_Val := 0;
            Hi_Val := 0;
         end;
      elsif Node_Valid (FRec.Sem_Type) and then Has_Sem (FRec.Sem_Type) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, FRec.Sem_Type);
         begin
            if SI.Has_Static_Lo and then SI.Has_Static_Hi then
               if SI.Static_Lo.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val) then
                  Lo_Val := A95_Univ.To_I64 (SI.Static_Lo.Int_Val);
               elsif SI.Static_Lo.Kind = A95_Univ.SV_Enum then
                  Lo_Val := SI.Static_Lo.Enum_Pos;
               else
                  return;
               end if;
               if SI.Static_Hi.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Hi.Int_Val) then
                  Hi_Val := A95_Univ.To_I64 (SI.Static_Hi.Int_Val);
               elsif SI.Static_Hi.Kind = A95_Univ.SV_Enum then
                  Hi_Val := SI.Static_Hi.Enum_Pos;
               else
                  return;
               end if;
               Is_Static := True;
            end if;
         end;
      end if;
   end Try_Get_Entry_Family_Bounds;

   procedure Get_Entry_Family_Bounds
     (Ctx    : A95_CG_State.Context;
      Fam_N  : Node_Id;
      Lo_Val : out Integer_64;
      Hi_Val : out Integer_64)
   is
      Unused : Boolean;
      pragma Warnings (Off, Unused);
   begin
      Try_Get_Entry_Family_Bounds (Ctx, Fam_N, Lo_Val, Hi_Val, Unused);
   end Get_Entry_Family_Bounds;

   procedure Find_Dyn_Entry (N : Node_Id; Info : out Dyn_Entry_Rec; Found : out Boolean) is
      Empty : Dyn_Entry_Rec;
   begin
      Info  := Empty;
      Found := False;
      if not Node_Valid (N) then
         return;
      end if;
      if Dyn_Entry_Maps.Contains (Dyn_Entry_Map, N) then
         Found := True;
         Info  := Dyn_Entry_Maps.Element (Dyn_Entry_Map, N);
         return;
      end if;
      declare
         R : constant Node_Rec := Get_Node (N);
      begin
         if Node_Valid (R.Sem_Decl) and then Dyn_Entry_Maps.Contains (Dyn_Entry_Map, R.Sem_Decl) then
            Found := True;
            Info  := Dyn_Entry_Maps.Element (Dyn_Entry_Map, R.Sem_Decl);
            return;
         end if;
         if Node_Valid (R.Sem_Def) then
            if Dyn_Entry_Maps.Contains (Dyn_Entry_Map, R.Sem_Def) then
               Found := True;
               Info  := Dyn_Entry_Maps.Element (Dyn_Entry_Map, R.Sem_Def);
               return;
            end if;
            declare
               D : constant Node_Id := Decl_Of_Def_Name (R.Sem_Def);
            begin
               if Node_Valid (D) and then Dyn_Entry_Maps.Contains (Dyn_Entry_Map, D) then
                  Found := True;
                  Info  := Dyn_Entry_Maps.Element (Dyn_Entry_Map, D);
                  return;
               end if;
            end;
         end if;
         if R.Elem_Kind = A_Defining_Name then
            declare
               D : constant Node_Id := Decl_Of_Def_Name (N);
            begin
               if Node_Valid (D) and then Dyn_Entry_Maps.Contains (Dyn_Entry_Map, D) then
                  Found := True;
                  Info  := Dyn_Entry_Maps.Element (Dyn_Entry_Map, D);
                  return;
               end if;
            end;
         end if;
      end;
   end Find_Dyn_Entry;

   function Load_Global_I64 (Ctx : A95_CG_State.Context; Sym : String; Pfx : String) return String is
      A : constant String := Next_Reg (Ctx.E, Pfx & "a");
      V : constant String := Next_Reg (Ctx.E, Pfx);
   begin
      Emit_Inst (Ctx.E, A & " = addr " & Sym);
      Emit_Inst (Ctx.E, V & " = load.i64 " & A & ", align 8");
      return V;
   end Load_Global_I64;

   -- Compute runtime entry index (i32) for an entry (handling static & dynamic families)
   function Emit_Entry_Idx_I32
     (Ctx       : A95_CG_State.Context;
      Entry_Ref : Node_Id;
      EI        : Entry_CG_Info;
      Idx_Expr  : Node_Id) return String
   is
      Has_DE : Boolean := False;
      DE     : Dyn_Entry_Rec;
   begin
      Find_Dyn_Entry (Entry_Ref, DE, Has_DE);
      if not EI.Is_Family or else not Node_Valid (Idx_Expr) then
         if Has_DE and then DE.Has_Dyn_Base then
            declare
               B64 : constant String := Load_Global_I64 (Ctx, To_String (DE.Base_Sym), "efbs");
               R32 : constant String := Next_Reg (Ctx.E, "ef32");
            begin
               Emit_Inst (Ctx.E, R32 & " = trunc.i32 " & B64);
               return R32;
            end;
         end if;
         return Img (EI.Base_Idx);
      end if;
      declare
         IV      : constant Expr_Val := Emit_Expr (Ctx, Idx_Expr);
         Idx_Uns : Boolean := False;
      begin
         if Node_Valid (IV.Ada_Type) then
            Idx_Uns := Get_Type_Info (Ctx, IV.Ada_Type).Is_Unsigned;
         end if;
         declare
            I64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (IV.Reg), To_String (IV.Pir_Type), Idx_Uns);
            LoR_U : Unbounded_String;
            HiR_U : Unbounded_String;
         begin
            if Has_DE and then DE.Is_Dyn_Bounds then
               LoR_U := To_Unbounded_String (Load_Global_I64 (Ctx, To_String (DE.Lo_Sym), "eflo"));
               HiR_U := To_Unbounded_String (Load_Global_I64 (Ctx, To_String (DE.Hi_Sym), "efhi"));
            else
               LoR_U := To_Unbounded_String (Emit_Int_Const (Ctx, EI.Fam_Lo, "i64", "eflo"));
               HiR_U := To_Unbounded_String (Emit_Int_Const (Ctx, EI.Fam_Hi, "i64", "efhi"));
            end if;
            declare
               LoR : constant String := To_String (LoR_U);
               HiR : constant String := To_String (HiR_U);
            begin
               if Ctx.Enable_Checks then
                  declare
                     BLo : constant String := Next_Reg (Ctx.E, "efbl");
                     BHi : constant String := Next_Reg (Ctx.E, "efbh");
                     Bad : constant String := Next_Reg (Ctx.E, "efbd");
                  begin
                     Emit_Inst (Ctx.E, BLo & " = cmp_lt_s.i64 " & I64 & ", " & LoR);
                     Emit_Inst (Ctx.E, BHi & " = cmp_gt_s.i64 " & I64 & ", " & HiR);
                     Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
                     Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                  end;
               end if;
               declare
                  Off : constant String := Next_Reg (Ctx.E, "efof");
                  Sum : constant String := Next_Reg (Ctx.E, "efsm");
                  R32 : constant String := Next_Reg (Ctx.E, "ef32");
               begin
                  Emit_Inst (Ctx.E, Off & " = sub.i64 " & I64 & ", " & LoR);
                  if Has_DE and then DE.Has_Dyn_Base then
                     declare
                        B64 : constant String := Load_Global_I64 (Ctx, To_String (DE.Base_Sym), "efbs");
                     begin
                        Emit_Inst (Ctx.E, Sum & " = add.i64 " & Off & ", " & B64);
                     end;
                  else
                     Emit_Inst (Ctx.E, Sum & " = add.i64 " & Off & ", " & Img (EI.Base_Idx));
                  end if;
                  Emit_Inst (Ctx.E, R32 & " = trunc.i32 " & Sum);
                  return R32;
               end;
            end;
         end;
      end;
   end Emit_Entry_Idx_I32;

   -- Bind entry parameters from packet pointer %Pkt_Reg into Ctx.Vars
   procedure Bind_Entry_Params_From_Packet
     (Ctx        : A95_CG_State.Context;
      Param_List : List_Slice;
      Pkt_Type   : String;
      Pkt_Reg    : String)
   is
      Field_Idx : Natural := 0;
   begin
      if Pkt_Type'Length = 0 or else List_Length (Param_List) = 0 then
         return;
      end if;
      for I in 1 .. List_Length (Param_List) loop
         declare
            PS   : constant Node_Id := List_Item (Param_List, I);
            PRec : constant Node_Rec := Get_Node (PS);
            Mode : constant Mode_Kinds := PRec.Mode_Kind;
         begin
            for J in 1 .. List_Length (PRec.L1) loop
               declare
                  DN          : constant Node_Id := List_Item (PRec.L1, J);
                  PT          : constant Node_Id := Param_Ada_Type (PS, DN);
                  TI          : constant Type_Info := Get_Type_Info (Ctx, PT);
                  Is_Mut_Disc : constant Boolean :=
                    Is_Out_Or_InOut (Mode)
                    and then TI.Kind = TK_Record
                    and then Has_Defaulted_Discriminants (PT);
                  FP          : constant String := Next_Reg (Ctx.E, "epf");
                  VI          : Var_Info;
               begin
                  Emit_Inst (Ctx.E, FP & " = field_ptr " & Pkt_Type & ", " & Pkt_Reg & ", " & Img (Field_Idx));
                  VI.Ada_Type   := PT;
                  VI.Owner_Subp := Ctx.Cur_Subp_Node;
                  VI.Align      := Natural'Max (1, TI.Align);

                  if TI.Kind = TK_Unconstrained_Array then
                     declare
                        Desc_P : constant String := Next_Reg (Ctx.E, "epdp");
                        Unp    : Expr_Val;
                     begin
                        Emit_Inst (Ctx.E, Desc_P & " = load.ptr " & FP & ", align 8");
                        A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Desc_P, PT, Unp);
                        VI.Kind       := VK_Uncon_Array_Param;
                        VI.Pir_Name   := Unp.Reg;
                        VI.Pir_Type   := To_Unbounded_String ("ptr");
                        VI.NDims      := Unp.NDims;
                        VI.First_Regs := Unp.First_Regs;
                        VI.Last_Regs  := Unp.Last_Regs;
                        VI.Has_Desc   := True;
                        VI.Desc_Global := To_Unbounded_String (Desc_P);
                     end;
                  elsif TI.Kind /= TK_Scalar then
                     declare
                        Obj_P : constant String := Next_Reg (Ctx.E, "epop");
                     begin
                        Emit_Inst (Ctx.E, Obj_P & " = load.ptr " & FP & ", align 8");
                        VI.Kind     := VK_Param_Ptr;
                        VI.Pir_Name := To_Unbounded_String (Obj_P);
                        VI.Pir_Type := To_Unbounded_String ("ptr");
                        if Is_Mut_Disc then
                           Field_Idx := Field_Idx + 1;
                           declare
                              CFP : constant String := Next_Reg (Ctx.E, "epcf");
                              CV  : constant String := Next_Reg (Ctx.E, "epcon");
                           begin
                              Emit_Inst (Ctx.E, CFP & " = field_ptr " & Pkt_Type & ", " & Pkt_Reg & ", " & Img (Field_Idx));
                              Emit_Inst (Ctx.E, CV & " = load.i8 " & CFP & ", align 1");
                              VI.Constrained_Reg := To_Unbounded_String (CV);
                           end;
                        elsif not Is_Unconstrained (PT)
                          or else (TI.Kind = TK_Record
                                   and then Has_Known_Discriminants (Full_Type_Decl (Base_Type_Decl (PT))))
                        then
                           VI.Is_Constrained := True;
                        end if;
                     end;
                  elsif Is_Out_Or_InOut (Mode) then
                     declare
                        Ptr_V : constant String := Next_Reg (Ctx.E, "eppv");
                     begin
                        Emit_Inst (Ctx.E, Ptr_V & " = load.ptr " & FP & ", align 8");
                        VI.Kind     := VK_Param_Ptr;
                        VI.Pir_Name := To_Unbounded_String (Ptr_V);
                        VI.Pir_Type := TI.Pir_Type;
                     end;
                  else
                     -- Scalar IN parameter stored by value in packet
                     declare
                        Loc : constant String := Next_Reg (Ctx.E, "eploc");
                        Val : constant String := Next_Reg (Ctx.E, "epval");
                        PTy : constant String := To_String (TI.Pir_Type);
                     begin
                        Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PTy & ", align " & Img (VI.Align));
                        Emit_Inst (Ctx.E, Val & " = load." & PTy & " " & FP & ", align " & Img (VI.Align));
                        Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & Loc & ", align " & Img (VI.Align));
                        VI.Kind     := VK_Local_Alloca;
                        VI.Pir_Name := To_Unbounded_String (Loc);
                        VI.Pir_Type := TI.Pir_Type;
                     end;
                  end if;

                  Store_In_Capture_Frame (Ctx, DN, PS, VI);
                  if Is_Mut_Disc and then Length (VI.Constrained_Reg) > 0
                    and then VI.Captured_Slot > 0
                    and then Length (Ctx.Cur_Frame_Reg) > 0
                    and then Length (Ctx.Cur_Frame_Type) > 0
                  then
                     declare
                        Loc_C : constant String := Next_Reg (Ctx.E, "epconl");
                        FS_C  : constant String := Next_Reg (Ctx.E, "epcfsc");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Loc_C & " = alloca i8, align 1");
                        Emit_Inst (Ctx.E, "store.i8 " & To_String (VI.Constrained_Reg) & ", " & Loc_C & ", align 1");
                        Emit_Inst (Ctx.E, FS_C & " = field_ptr " & To_String (Ctx.Cur_Frame_Type) & ", "
                          & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (VI.Captured_Slot + 1));
                        Emit_Inst (Ctx.E, "store.ptr " & Loc_C & ", " & FS_C & ", align 8");
                     end;
                  end if;
                  Var_Maps.Include (Ctx.Vars, DN, VI);
                  Field_Idx := Field_Idx + 1;
               end;
            end loop;
         end;
      end loop;
   end Bind_Entry_Params_From_Packet;

   -- Bind discriminants and private components of a protected object from %Prot_Reg into Ctx.Vars
   procedure Bind_Protected_Components
     (Ctx       : A95_CG_State.Context;
      Prot_Spec : Node_Id;
      Prot_Reg  : String)
   is
      PDef   : constant Node_Id := Prot_Def_Of (Prot_Spec);
      Offset : Natural := 16; -- offset 0 = runtime header ptr, offset 8 = enclosing SL ptr
      DSlots : Disc_Slot_Vecs.Vector;
      DSize  : Natural;
   begin
      -- Ensure Layout_Protected_Type populated Ctx.Fields
      declare
         Dummy_TI : constant Type_Info := Get_Type_Info (Ctx, Prot_Spec);
         pragma Unreferenced (Dummy_TI);
      begin
         null;
      end;

      -- 1. Bind discriminants first
      if Has_Known_Discriminants (Prot_Spec) then
         Collect_Disc_Slots (Ctx, Prot_Spec, Use_Fields => True, Slots => DSlots, Tot_Size => DSize);
         Bind_Disc_Slots (Ctx, Prot_Reg, DSlots);
      end if;

      if not Node_Valid (PDef) then
         return;
      end if;
      declare
         Priv_Items : constant List_Slice := Get_Node (PDef).L2;
      begin
         for I in 1 .. List_Length (Priv_Items) loop
            declare
               Item : constant Node_Id := List_Item (Priv_Items, I);
               IRec : constant Node_Rec := Get_Node (Item);
            begin
               if IRec.Elem_Kind = A_Declaration and then IRec.Decl_Kind = A_Component_Declaration then
                  for J in 1 .. List_Length (IRec.L1) loop
                     declare
                        DN   : constant Node_Id := List_Item (IRec.L1, J);
                        CT   : constant Node_Id := Param_Ada_Type (Item, DN);
                        TI   : constant Type_Info := Get_Type_Info (Ctx, CT);
                        Al   : constant Natural := Natural'Max (1, TI.Align);
                        Key  : constant Unsigned_64 := Make_Pair_Key (Prot_Spec, DN);
                        BOff : Natural;
                        PtrR : constant String := Next_Reg (Ctx.E, "pcomp");
                        VI   : Var_Info;
                     begin
                        if Field_Maps.Contains (Ctx.Fields, Key) then
                           BOff := Field_Maps.Element (Ctx.Fields, Key).Byte_Offset;
                        else
                           -- Align offset sequentially after header + SL
                           if Al > 1 and then (Offset mod Al) /= 0 then
                              Offset := Offset + (Al - (Offset mod Al));
                           end if;
                           BOff := Offset;
                           Offset := Offset + Natural'Max (1, TI.Byte_Size);
                        end if;
                        Emit_Inst (Ctx.E, PtrR & " = ptr_add.i64 " & Prot_Reg & ", " & Img (BOff));
                        VI.Kind       := VK_Param_Ptr;
                        VI.Pir_Name   := To_Unbounded_String (PtrR);
                        if TI.Kind = TK_Scalar then
                           VI.Pir_Type := TI.Pir_Type;
                        else
                           VI.Pir_Type := To_Unbounded_String ("ptr");
                        end if;
                        VI.Ada_Type   := CT;
                        VI.Align      := Al;
                        VI.Owner_Subp := Ctx.Cur_Subp_Node;
                        Var_Maps.Include (Ctx.Vars, DN, VI);
                     end;
                  end loop;
               end if;
            end;
         end loop;
      end;
   end Bind_Protected_Components;

   -- If an entry prefix identifier (e.g. `Worker` in `procedure R renames Worker.Send`)
   -- was not stamped with Sem_Def/Sem_Decl by semantic analysis, resolve it from Ctx.Vars.
   function Ensure_Stamped_Prefix
     (Ctx        : A95_CG_State.Context;
      Pfx        : Node_Id;
      Owner_Decl : Node_Id) return Node_Id
   is
      PR : Node_Rec;
   begin
      if not Node_Valid (Pfx) then
         return Pfx;
      end if;
      PR := Get_Node (Pfx);
      if PR.Elem_Kind /= An_Expression
        or else (PR.Expr_Kind /= An_Identifier and then PR.Expr_Kind /= A_Selected_Component)
        or else Node_Valid (PR.Sem_Def)
      then
         return Pfx;
      end if;
      if PR.Expr_Kind = An_Identifier and then Node_Valid (PR.Sem_Decl) then
         declare
            Def : constant Node_Id := First_Def_Name (PR.Sem_Decl);
            N   : constant Node_Id := New_Node (PR.Unit, An_Expression);
            NR  : Node_Rec := PR;
         begin
            NR.Id      := N;
            if Node_Valid (Def) then
               NR.Sem_Def := Def;
            else
               NR.Sem_Def := PR.Sem_Decl;
            end if;
            Set_Node (N, NR);
            return N;
         end;
      end if;
      if PR.Expr_Kind = A_Selected_Component then
         if not Node_Valid (PR.C2) or else Node_Valid (Get_Node (PR.C2).Sem_Def)
           or else Node_Valid (Get_Node (PR.C2).Sem_Decl)
         then
            return Pfx;
         end if;
      end if;

      declare
         Is_Sel      : constant Boolean := (PR.Expr_Kind = A_Selected_Component);
         Want_Name_U : Unbounded_String;
         Pkg_Hint_U  : Unbounded_String;
      begin
         if Is_Sel then
            Want_Name_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (PR.C2).Name)));
         else
            Want_Name_U := To_Unbounded_String (To_Lower (Name_Text (PR.Name)));
         end if;
         if Is_Sel and then Node_Valid (PR.C1)
           and then Get_Node (PR.C1).Elem_Kind = An_Expression
           and then Get_Node (PR.C1).Expr_Kind = An_Identifier
         then
            Pkg_Hint_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (PR.C1).Name)));
         end if;
         declare
            Want_Name : constant String := To_String (Want_Name_U);
            Pkg_Hint  : constant String := To_String (Pkg_Hint_U);
            Best_Key  : Node_Id := Nil_Node_Id;
            Best_Rank : Natural := 0;
            Best_Subp : Node_Id := Nil_Node_Id;
            Best_SRk  : Natural := 0;

            function Subp_Is_Enclosing (Owner : Node_Id) return Boolean is
               Cur : Node_Id := Ctx.Cur_Subp_Node;
            begin
               if not Node_Valid (Owner) then
                  return True;
               end if;
               for Step in 1 .. 32 loop
                  exit when not Node_Valid (Cur);
                  if Cur = Owner then
                     return True;
                  end if;
                  exit when not Subp_Maps.Contains (Ctx.Subps, Cur);
                  Cur := Subp_Maps.Element (Ctx.Subps, Cur).Parent_Subp;
               end loop;
               return False;
            end Subp_Is_Enclosing;

            function Type_Matches_Owner (Ada_T : Node_Id) return Boolean is
               T : Node_Id := Ada_T;
            begin
               if not Node_Valid (Owner_Decl) or else not Node_Valid (T) then
                  return False;
               end if;
               if Is_Access_To_Object (T) then
                  declare
                     DT : constant Node_Id := Designated_Type (T);
                  begin
                     if Node_Valid (DT) then
                        T := DT;
                     end if;
                  end;
               end if;
               return Resolve_Task_Decl (T) = Owner_Decl
                 or else Resolve_Prot_Decl (T) = Owner_Decl;
            end Type_Matches_Owner;

            function Parent_Matches_Hint (Decl_N : Node_Id) return Boolean is
               Cur : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Decl_N) then
                  Cur := Get_Node (Decl_N).Parent;
               end if;
               if Pkg_Hint'Length = 0 then
                  return False;
               end if;
               for Step in 1 .. 4 loop
                  exit when not Node_Valid (Cur);
                  declare
                     CR  : constant Node_Rec := Get_Node (Cur);
                     PDN : constant Node_Id  := First_Def_Name (Cur);
                  begin
                     if CR.Elem_Kind = A_Declaration
                       and then (CR.Decl_Kind = A_Package_Declaration or else CR.Decl_Kind = A_Package_Body_Declaration)
                       and then Node_Valid (PDN)
                       and then To_Lower (Name_Text (Get_Node (PDN).Name)) = Pkg_Hint
                     then
                        return True;
                     end if;
                     Cur := CR.Parent;
                  end;
               end loop;
               return False;
            end Parent_Matches_Hint;
         begin
            declare
               C : Var_Maps.Cursor := Var_Maps.First (Ctx.Vars);
            begin
               while Var_Maps.Has_Element (C) loop
                  declare
                     K     : constant Node_Id := Var_Maps.Key (C);
                     VI    : constant Var_Info := Var_Maps.Element (C);
                     KR    : constant Node_Rec := Get_Node (K);
                     KNm_U : Unbounded_String;
                  begin
                     if KR.Elem_Kind = A_Defining_Name then
                        KNm_U := To_Unbounded_String (To_Lower (Name_Text (KR.Name)));
                     elsif Node_Valid (First_Def_Name (K)) then
                        KNm_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (First_Def_Name (K)).Name)));
                     end if;
                     if To_String (KNm_U) = Want_Name and then Subp_Is_Enclosing (VI.Owner_Subp) then
                        declare
                           Rank : Natural := 1;
                           KDcl : Node_Id := K;
                        begin
                           if KR.Elem_Kind = A_Defining_Name then
                              KDcl := Decl_Of_Def_Name (K);
                           end if;
                           if Node_Valid (VI.Owner_Subp) then
                              Rank := Rank + 2;
                           end if;
                           if Type_Matches_Owner (VI.Ada_Type) then
                              Rank := Rank + 4;
                           end if;
                           if KR.Elem_Kind = A_Defining_Name then
                              Rank := Rank + 1;
                           end if;
                           if Parent_Matches_Hint (KDcl) then
                              Rank := Rank + 8;
                           end if;
                           if Rank > Best_Rank then
                              Best_Rank := Rank;
                              Best_Key  := K;
                           end if;
                        end;
                     end if;
                  end;
                  Var_Maps.Next (C);
               end loop;
            end;

            -- Also search parameterless functions returning the task/protected type
            -- (e.g. `PROCEDURE FUNC1 RENAMES FUNC.FUNC.Q;` where `FUNC.FUNC` is a function call!)
            declare
               C : Subp_Maps.Cursor := Subp_Maps.First (Ctx.Subps);
            begin
               while Subp_Maps.Has_Element (C) loop
                  declare
                     K  : constant Node_Id := Subp_Maps.Key (C);
                     SI : constant Subp_Info := Subp_Maps.Element (C);
                  begin
                     if SI.Is_Function and then Node_Valid (SI.Decl_Node)
                       and then List_Length (Get_Node (SI.Decl_Node).L2) = 0
                       and then Type_Matches_Owner (SI.Ret_Type)
                       and then Subp_Is_Enclosing (SI.Parent_Subp)
                     then
                        declare
                           DN    : constant Node_Id := First_Def_Name (SI.Decl_Node);
                           KNm_U : Unbounded_String;
                           Rk    : Natural := 4;
                        begin
                           if Node_Valid (DN) then
                              KNm_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (DN).Name)));
                           end if;
                           if To_String (KNm_U) = Want_Name then
                              if Parent_Matches_Hint (SI.Decl_Node) then
                                 Rk := Rk + 8;
                              end if;
                              if Node_Valid (SI.Parent_Subp) then
                                 Rk := Rk + 2;
                              end if;
                              if Rk > Best_SRk then
                                 Best_SRk  := Rk;
                                 Best_Subp := K;
                              end if;
                           end if;
                        end;
                     end if;
                  end;
                  Subp_Maps.Next (C);
               end loop;
            end;

            if Best_SRk > Best_Rank and then Node_Valid (Best_Subp) then
               declare
                  SI  : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Best_Subp);
                  Def : constant Node_Id := First_Def_Name (SI.Decl_Node);
                  N   : constant Node_Id := New_Node (PR.Unit, An_Expression);
                  NR  : Node_Rec := PR;
               begin
                  NR.Id       := N;
                  if Node_Valid (Def) then
                     NR.Sem_Def := Def;
                  else
                     NR.Sem_Def := SI.Decl_Node;
                  end if;
                  NR.Sem_Decl := SI.Decl_Node;
                  NR.Sem_Type := SI.Ret_Type;
                  Set_Node (N, NR);
                  return N;
               end;
            elsif Node_Valid (Best_Key) then
               declare
                  VI  : constant Var_Info := Var_Maps.Element (Ctx.Vars, Best_Key);
                  Def : Node_Id;
                  Dcl : Node_Id;
                  N   : constant Node_Id := New_Node (PR.Unit, An_Expression);
                  NR  : Node_Rec := PR;
               begin
                  if Get_Node (Best_Key).Elem_Kind = A_Defining_Name then
                     Def := Best_Key;
                     Dcl := Decl_Of_Def_Name (Best_Key);
                  else
                     Def := First_Def_Name (Best_Key);
                     Dcl := Best_Key;
                  end if;
                  NR.Id       := N;
                  if Node_Valid (Def) then
                     NR.Sem_Def := Def;
                  else
                     NR.Sem_Def := Best_Key;
                  end if;
                  NR.Sem_Decl := Dcl;
                  NR.Sem_Type := VI.Ada_Type;
                  Set_Node (N, NR);
                  return N;
               end;
            end if;
         end;
      end;

      return Pfx;
   end Ensure_Stamped_Prefix;

   -- Evaluate a task expression to a task handle pointer (dereferencing array/record slots and access-to-task)
   function Emit_Task_Handle_Expr
     (Ctx        : A95_CG_State.Context;
      Task_Expr  : Node_Id;
      Owner_Decl : Node_Id := Nil_Node_Id) return String
   is
      Pfx : constant Node_Id := Ensure_Stamped_Prefix (Ctx, Task_Expr, Owner_Decl);
      TV  : constant Expr_Val := Emit_Expr (Ctx, Pfx);
   begin
      if Length (TV.Reg) = 0 then
         -- RM 8.6(17): Current task instance inside a task type body is resolved by sem
         -- to an implicit A_Constant_Declaration with Sem_Decl pointing to the task spec.
         if Node_Valid (Pfx) then
            declare
               PR   : constant Node_Rec := Get_Node (Pfx);
               Def  : Node_Id := PR.Sem_Def;
               Decl : Node_Id := PR.Sem_Decl;
            begin
               if PR.Elem_Kind = An_Expression and then PR.Expr_Kind = A_Selected_Component
                 and then Node_Valid (PR.C2)
               then
                  if not Node_Valid (Def) then
                     Def := Get_Node (PR.C2).Sem_Def;
                  end if;
                  if not Node_Valid (Decl) then
                     Decl := Get_Node (PR.C2).Sem_Decl;
                  end if;
               end if;
               if not Node_Valid (Decl) and then Node_Valid (Def) then
                  Decl := Decl_Of_Def_Name (Def);
               end if;
               if Node_Valid (Decl)
                 and then Get_Node (Decl).Elem_Kind = A_Declaration
                 and then Get_Node (Decl).Decl_Kind = A_Constant_Declaration
                 and then Get_Node (Decl).Is_Part_Of_Implicit
                 and then Node_Valid (Get_Node (Decl).Sem_Decl)
               then
                  Decl := Get_Node (Decl).Sem_Decl;
               end if;
               if Node_Valid (Decl) then
                  declare
                     Found : Boolean := False;
                     VI    : Var_Info;
                     DN    : constant Node_Id := First_Def_Name (Decl);
                  begin
                     if Var_Maps.Contains (Ctx.Vars, Decl) then
                        VI    := Var_Maps.Element (Ctx.Vars, Decl);
                        Found := True;
                     elsif Node_Valid (DN) and then Var_Maps.Contains (Ctx.Vars, DN) then
                        VI    := Var_Maps.Element (Ctx.Vars, DN);
                        Found := True;
                     end if;
                     if Found then
                        declare
                           Addr : constant String := Emit_Var_Addr (Ctx, VI);
                           TH   : constant String := Next_Reg (Ctx.E, "thci");
                        begin
                           Emit_Inst (Ctx.E, TH & " = load.ptr " & Addr & ", align 8");
                           return TH;
                        end;
                     elsif Length (Ctx.Cur_Task_Reg) > 0
                       and then ((Get_Node (Decl).Decl_Kind = A_Task_Type_Declaration or else Get_Node (Decl).Decl_Kind = A_Single_Task_Declaration)
                                 or else Is_Task_Type (Decl))
                     then
                        return To_String (Ctx.Cur_Task_Reg);
                     end if;
                  end;
               end if;
            end;
         end if;
         return "";
      end if;
      if TV.Kind = EK_Addr then
         -- Indexed task array element W(I), record component R.T, or explicit P.all
         declare
            TH : constant String := Next_Reg (Ctx.E, "th");
         begin
            Emit_Inst (Ctx.E, TH & " = load.ptr " & To_String (TV.Reg) & ", align 8");
            return TH;
         end;
      elsif Node_Valid (TV.Ada_Type) and then Is_Access_To_Object (TV.Ada_Type) then
         -- Access-to-task implicit dereference P.Entry: P points to 8-byte heap cell holding task handle
         if Ctx.Enable_Checks then
            declare
               Is_N : constant String := Next_Reg (Ctx.E, "tnul");
            begin
               Emit_Inst (Ctx.E, Is_N & " = cmp_eq.ptr " & To_String (TV.Reg) & ", null");
               Emit_Check_Fail_If (Ctx, Is_N, Constraint_Error_Tag (Ctx));
            end;
         end if;
         declare
            TH : constant String := Next_Reg (Ctx.E, "th");
         begin
            Emit_Inst (Ctx.E, TH & " = load.ptr " & To_String (TV.Reg) & ", align 8");
            return TH;
         end;
      else
         return To_String (TV.Reg);
      end if;
   end Emit_Task_Handle_Expr;

   -- Resolve called entry expression (T.E, T.E(I), or E) -> (Target_Obj_Ptr, EI, Entry_Decl, Entry_Idx_I32)
   procedure Resolve_Entry_Call_Target
     (Ctx        : A95_CG_State.Context;
      Call_Node  : Node_Id;
      Target_Ptr : out Unbounded_String;
      EI         : out Entry_CG_Info;
      Found_EI   : out Boolean;
      Idx_I32    : out Unbounded_String;
      Entry_Decl : out Node_Id)
   is
      CRec     : constant Node_Rec := Get_Node (Call_Node);
      Called   : Node_Id := CRec.C1;
      Idx_Expr : Node_Id := Nil_Node_Id;
      Entry_Ref : Node_Id := Nil_Node_Id;

      function Extract_Entry_Decl (N : Node_Id) return Node_Id is
      begin
         if not Node_Valid (N) then
            return Nil_Node_Id;
         end if;
         declare
            R : constant Node_Rec := Get_Node (N);
         begin
            if Node_Valid (R.Sem_Decl) and then Get_Node (R.Sem_Decl).Decl_Kind = An_Entry_Declaration then
               return R.Sem_Decl;
            elsif Node_Valid (R.Sem_Def) then
               declare
                  D : constant Node_Id := Decl_Of_Def_Name (R.Sem_Def);
               begin
                  if Node_Valid (D) and then Get_Node (D).Decl_Kind = An_Entry_Declaration then
                     return D;
                  end if;
               end;
            end if;
         end;
         return Nil_Node_Id;
      end Extract_Entry_Decl;
   begin
      Target_Ptr := Null_Unbounded_String;
      Found_EI   := False;
      Idx_I32    := To_Unbounded_String ("0");
      Entry_Decl := Nil_Node_Id;

      if not Node_Valid (Called) then
         return;
      end if;

      -- Follow procedure renamings targeting entries (e.g. for conditional/timed entry calls)
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Called);
         declare
            CR : constant Node_Rec := Get_Node (Called);
            TD : Node_Id := Nil_Node_Id;
         begin
            if CR.Elem_Kind = An_Expression and then CR.Expr_Kind = An_Identifier then
               TD := CR.Sem_Decl;
               if not Node_Valid (TD) and then Node_Valid (CR.Sem_Def) then
                  TD := Decl_Of_Def_Name (CR.Sem_Def);
               end if;
            elsif CR.Elem_Kind = An_Expression and then CR.Expr_Kind = A_Selected_Component
              and then Node_Valid (CR.C2)
            then
               TD := Get_Node (CR.C2).Sem_Decl;
               if not Node_Valid (TD) and then Node_Valid (Get_Node (CR.C2).Sem_Def) then
                  TD := Decl_Of_Def_Name (Get_Node (CR.C2).Sem_Def);
               end if;
            end if;
            if Node_Valid (TD)
              and then Get_Node (TD).Decl_Kind = A_Procedure_Renaming_Declaration
              and then Node_Valid (Get_Node (TD).C2)
            then
               Called := Get_Node (TD).C2;
            else
               exit;
            end if;
         end;
      end loop;

      -- Unwrap entry family indexing: T.E(I) (parsed as An_Indexed_Component or A_Function_Call)
      if Get_Node (Called).Elem_Kind = An_Expression
        and then (Get_Node (Called).Expr_Kind = An_Indexed_Component or else Get_Node (Called).Expr_Kind = A_Function_Call)
      then
         declare
            IX : constant Node_Rec := Get_Node (Called);
         begin
            if List_Length (IX.L1) >= 1 then
               declare
                  It : constant Node_Id := List_Item (IX.L1, 1);
               begin
                  if Get_Node (It).Elem_Kind = An_Association and then Node_Valid (Get_Node (It).C2) then
                     Idx_Expr := Get_Node (It).C2;
                  else
                     Idx_Expr := It;
                  end if;
               end;
            end if;
            Called := IX.C1;
         end;
      end if;

      declare
         KRec : constant Node_Rec := Get_Node (Called);
      begin
         if KRec.Elem_Kind = An_Expression and then KRec.Expr_Kind = A_Selected_Component then
            -- Prefix is task or protected object; Selector is entry name
            Find_Entry_Info (Ctx, KRec.C2, EI, Found_EI);
            Entry_Ref := KRec.C2;
            if not Found_EI then
               Find_Entry_Info (Ctx, Called, EI, Found_EI);
               Entry_Ref := Called;
            end if;
            Entry_Decl := Extract_Entry_Decl (KRec.C2);
            if not Node_Valid (Entry_Decl) then
               Entry_Decl := Extract_Entry_Decl (Called);
            end if;
            -- Ensure owner spec is registered if entry wasn't found yet
            if not Found_EI and then Node_Valid (KRec.C1) then
               declare
                  PT : Node_Id := Get_Node (KRec.C1).Sem_Type;
               begin
                  if Node_Valid (PT) then
                     if Is_Access_To_Object (PT) then
                        declare
                           DT : constant Node_Id := Designated_Type (PT);
                        begin
                           if Node_Valid (DT) then
                              PT := DT;
                           end if;
                        end;
                     end if;
                     if Is_Task_Type (PT) then
                        Register_Task_Spec (Ctx, Resolve_Task_Decl (PT), Nil_Node_Id);
                     elsif Is_Protected_Type (PT) then
                        Register_Protected_Spec (Ctx, Resolve_Prot_Decl (PT));
                     end if;
                     Find_Entry_Info (Ctx, KRec.C2, EI, Found_EI);
                     Entry_Ref := KRec.C2;
                     if not Found_EI then
                        Find_Entry_Info (Ctx, Called, EI, Found_EI);
                        Entry_Ref := Called;
                     end if;
                  end if;
               end;
            end if;

            if Found_EI and then EI.Is_Protected then
               declare
                  Pfx : constant Node_Id := Ensure_Stamped_Prefix (Ctx, KRec.C1, EI.Owner_Node);
                  PV  : constant Expr_Val := Emit_LValue (Ctx, Pfx);
               begin
                  if Length (PV.Reg) > 0 and then Node_Valid (PV.Ada_Type)
                    and then Is_Access_To_Object (PV.Ada_Type)
                  then
                     declare
                        Ptr_V : constant String := Next_Reg (Ctx.E, "ppv");
                     begin
                        Emit_Inst (Ctx.E, Ptr_V & " = load.ptr " & To_String (PV.Reg) & ", align 8");
                        if Ctx.Enable_Checks then
                           declare
                              Is_N : constant String := Next_Reg (Ctx.E, "pnul");
                           begin
                              Emit_Inst (Ctx.E, Is_N & " = cmp_eq.ptr " & Ptr_V & ", null");
                              Emit_Check_Fail_If (Ctx, Is_N, Constraint_Error_Tag (Ctx));
                           end;
                        end if;
                        Target_Ptr := To_Unbounded_String (Ptr_V);
                     end;
                  else
                     Target_Ptr := PV.Reg;
                  end if;
               end;
            else
               Target_Ptr := To_Unbounded_String (Emit_Task_Handle_Expr (Ctx, KRec.C1, EI.Owner_Node));
            end if;
         else
            -- Direct entry name (e.g. requeue or call inside own protected/task body)
            Find_Entry_Info (Ctx, Called, EI, Found_EI);
            Entry_Ref := Called;
            Entry_Decl := Extract_Entry_Decl (Called);
            if Found_EI and then EI.Is_Protected then
               Target_Ptr := Ctx.Cur_Prot_Reg;
            elsif Found_EI and then Node_Valid (EI.Owner_Node) then
               -- RM 8.6(17), 9.5.3: Unqualified entry call inside a nested task/subprogram
               -- may target an ENCLOSING task (not Ctx.Cur_Task_Reg); look up owner handle!
               declare
                  Found_V : Boolean := False;
                  VI      : Var_Info;
                  ODN     : constant Node_Id := First_Def_Name (EI.Owner_Node);
               begin
                  if Var_Maps.Contains (Ctx.Vars, EI.Owner_Node) then
                     VI      := Var_Maps.Element (Ctx.Vars, EI.Owner_Node);
                     Found_V := True;
                  elsif Node_Valid (ODN) and then Var_Maps.Contains (Ctx.Vars, ODN) then
                     VI      := Var_Maps.Element (Ctx.Vars, ODN);
                     Found_V := True;
                  end if;
                  if Found_V and then VI.Owner_Subp /= Ctx.Cur_Subp_Node then
                     declare
                        Addr : constant String := Emit_Var_Addr (Ctx, VI);
                        TH   : constant String := Next_Reg (Ctx.E, "thencl");
                     begin
                        Emit_Inst (Ctx.E, TH & " = load.ptr " & Addr & ", align 8");
                        Target_Ptr := To_Unbounded_String (TH);
                     end;
                  else
                     Target_Ptr := Ctx.Cur_Task_Reg;
                  end if;
               end;
            else
               Target_Ptr := Ctx.Cur_Task_Reg;
            end if;
         end if;
      end;

      if Found_EI then
         declare
            Target_E : Node_Id := Entry_Ref;
         begin
            if Node_Valid (Entry_Decl) then
               Target_E := Entry_Decl;
            end if;
            Idx_I32 := To_Unbounded_String (Emit_Entry_Idx_I32 (Ctx, Target_E, EI, Idx_Expr));
         end;
      end if;
   end Resolve_Entry_Call_Target;

   -- Pack actual arguments into a stack-allocated entry packet struct and return its ptr
   type Out_Copyback is record
      LVal_Ptr         : Unbounded_String;
      Tmp_Ptr          : Unbounded_String;
      Src_Pir          : Unbounded_String;
      Src_Type         : Node_Id := Nil_Node_Id;
      Src_Align        : Natural := 4;
      Dst_Pir          : Unbounded_String;
      Dst_Type         : Node_Id := Nil_Node_Id;
      Dst_Align        : Natural := 4;
      Is_Bitfield      : Boolean := False;
      Bit_Off          : Natural := 0;
      Bit_Size         : Natural := 0;
      Field_Span_Bytes : Natural := 0;
      Is_Bit_Packed    : Boolean := False;
      Bit_Idx_Reg      : Unbounded_String;
      Is_Composite_Rep : Boolean := False;
      Conv_Chain       : Node_Vecs.Vector;
   end record;
   package Out_Copyback_Vecs is new A95_Containers.Vectors (Natural, Out_Copyback);

   procedure Pack_Entry_Args
     (Ctx        : A95_CG_State.Context;
      Entry_Decl : Node_Id;
      Pkt_Type   : String;
      Args_Slice : List_Slice;
      Copybacks  : out Out_Copyback_Vecs.Vector;
      Pkt_Out    : out Unbounded_String)
   is
      ERec    : constant Node_Rec := Get_Node (Entry_Decl);
      Params  : constant List_Slice := ERec.L2;
      Pkt_R   : constant String := Next_Reg (Ctx.E, "epkt");
      FIdx    : Natural := 0;
      Pos_Arg : Natural := 0;

      -- Find actual expression corresponding to formal index / defining name
      function Find_Actual (Pos_Idx : Positive; Formal_Def : Node_Id) return Node_Id is
         FN_U : Unbounded_String;
      begin
         if Node_Valid (Formal_Def) then
            FN_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (Formal_Def).Name)));
         end if;
         for K in 1 .. List_Length (Args_Slice) loop
            declare
               A    : constant Node_Id := List_Item (Args_Slice, K);
               ARec : constant Node_Rec := Get_Node (A);
            begin
               if ARec.Elem_Kind = An_Association and then Node_Valid (ARec.C1) then
                  if To_Lower (Name_Text (Get_Node (ARec.C1).Name)) = To_String (FN_U) then
                     return ARec.C2;
                  end if;
               end if;
            end;
         end loop;
         if Pos_Idx <= List_Length (Args_Slice) then
            declare
               A    : constant Node_Id := List_Item (Args_Slice, Pos_Idx);
               ARec : constant Node_Rec := Get_Node (A);
            begin
               if ARec.Elem_Kind = An_Association then
                  if not Node_Valid (ARec.C1) then
                     return ARec.C2;
                  end if;
               else
                  return A;
               end if;
            end;
         end if;
         return Nil_Node_Id;
      end Find_Actual;
   begin
      Out_Copyback_Vecs.Clear (Copybacks);
      if Pkt_Type'Length = 0 then
         Pkt_Out := To_Unbounded_String ("null");
         return;
      end if;

      Emit_Entry_Alloca (Ctx.E, Pkt_R & " = alloca " & Pkt_Type & ", align 8");

      for I in 1 .. List_Length (Params) loop
         declare
            PS   : constant Node_Id := List_Item (Params, I);
            PRec : constant Node_Rec := Get_Node (PS);
            Mode : constant Mode_Kinds := PRec.Mode_Kind;
         begin
            for J in 1 .. List_Length (PRec.L1) loop
               Pos_Arg := Pos_Arg + 1;
               declare
                  DN   : constant Node_Id := List_Item (PRec.L1, J);
                  PT   : constant Node_Id := Param_Ada_Type (PS, DN);
                  TI   : constant Type_Info := Get_Type_Info (Ctx, PT);
                  Act  : Node_Id := Find_Actual (Pos_Arg, DN);
                  FP   : constant String := Next_Reg (Ctx.E, "epfp");
               begin
                  if not Node_Valid (Act) then
                     Act := PRec.C2; -- default parameter expression
                  end if;
                  Emit_Inst (Ctx.E, FP & " = field_ptr " & Pkt_Type & ", " & Pkt_R & ", " & Img (FIdx));

                  if TI.Kind = TK_Unconstrained_Array then
                     declare
                        EV : Expr_Val;
                     begin
                        if Is_Out_Or_InOut (Mode) then
                           EV := Emit_LValue (Ctx, Act);
                        else
                           EV := Emit_Expr (Ctx, Act, PT);
                        end if;
                        declare
                           ND    : constant Natural := Natural'Max (1, Natural'Max (EV.NDims, TI.NDims));
                           DP    : constant String := Next_Reg (Ctx.E, "epds");
                           DTy   : constant String := Get_Arr_Desc_Type (Ctx, ND);
                           F_Arr : Str_Array;
                           L_Arr : Str_Array;
                        begin
                           for D in 1 .. ND loop
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, EV, D, F_Arr (D), L_Arr (D));
                           end loop;
                           Emit_Entry_Alloca (Ctx.E, DP & " = alloca " & DTy & ", align 8");
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                             (Ctx, DP, To_String (EV.Reg), F_Arr, L_Arr, ND);
                           Emit_Inst (Ctx.E, "store.ptr " & DP & ", " & FP & ", align 8");
                        end;
                     end;
                  elsif TI.Kind /= TK_Scalar then
                     declare
                        Is_Mut_Disc : constant Boolean :=
                          Is_Out_Or_InOut (Mode)
                          and then TI.Kind = TK_Record
                          and then Has_Defaulted_Discriminants (PT);
                        Inner_Act   : Node_Id := Act;
                        Conv_Chain  : Node_Vecs.Vector;
                        Handled_RC  : Boolean := False;

                        function Constrained_Flag_For (Expr_N : Node_Id; Ev_Type : Node_Id) return String is
                           function Check_Def_Node (ADef : Node_Id) return String is
                           begin
                              if Node_Valid (ADef) and then Var_Maps.Contains (Ctx.Vars, ADef) then
                                 declare
                                    AVI : constant Var_Info := Var_Maps.Element (Ctx.Vars, ADef);
                                 begin
                                    if Length (AVI.Constrained_Reg) > 0 then
                                       return To_String (AVI.Constrained_Reg);
                                    elsif AVI.Is_Constrained or else not Is_Unconstrained (AVI.Ada_Type) then
                                       return "1";
                                    else
                                       return "0";
                                    end if;
                                 end;
                              end if;
                              return "";
                           end Check_Def_Node;
                        begin
                           if Node_Valid (Expr_N) and then Get_Node (Expr_N).Elem_Kind = An_Expression then
                              declare
                                 AR : constant Node_Rec := Get_Node (Expr_N);
                              begin
                                 if AR.Expr_Kind = An_Identifier then
                                    declare
                                       ADef : Node_Id := AR.Sem_Decl;
                                    begin
                                       if Node_Valid (AR.Sem_Def) then
                                          ADef := AR.Sem_Def;
                                       end if;
                                       declare
                                          R : constant String := Check_Def_Node (ADef);
                                       begin
                                          if R'Length > 0 then
                                             return R;
                                          elsif not Is_Unconstrained (Ev_Type) then
                                             return "1";
                                          end if;
                                       end;
                                    end;
                                 elsif AR.Expr_Kind = A_Selected_Component and then Node_Valid (AR.C2) then
                                    declare
                                       SR   : constant Node_Rec := Get_Node (AR.C2);
                                       SDef : Node_Id := SR.Sem_Decl;
                                    begin
                                       if Node_Valid (SR.Sem_Def) then
                                          SDef := SR.Sem_Def;
                                       end if;
                                       declare
                                          R : constant String := Check_Def_Node (SDef);
                                       begin
                                          if R'Length > 0 then
                                             return R;
                                          end if;
                                          if Node_Valid (SDef)
                                            and then Node_Valid (Decl_Of_Def_Name (SDef))
                                            and then Get_Node (Decl_Of_Def_Name (SDef)).Decl_Kind = A_Component_Declaration
                                          then
                                             return "1";
                                          elsif not Is_Unconstrained (Ev_Type) then
                                             return "1";
                                          end if;
                                       end;
                                    end;
                                 elsif (AR.Expr_Kind = An_Explicit_Dereference or else AR.Expr_Kind = An_Indexed_Component)
                                   or else not Is_Unconstrained (Ev_Type)
                                 then
                                    return "1";
                                 end if;
                              end;
                           end if;
                           return "0";
                        end Constrained_Flag_For;
                     begin
                        -- RM 13.6: Untagged record view conversion (change of representation) on out / in out
                        if Is_Out_Or_InOut (Mode) and then TI.Kind = TK_Record and then not TI.Is_Tagged then
                           A95_CG_Expr.Call.Peel_View_Conversions (Act, Inner_Act, Conv_Chain);
                           if not Node_Vecs.Is_Empty (Conv_Chain) then
                              declare
                                 LV : constant Expr_Val := Emit_LValue (Ctx, Inner_Act);
                              begin
                                 if Node_Valid (LV.Ada_Type)
                                   and then Base_Type_Decl (PT) /= Base_Type_Decl (LV.Ada_Type)
                                 then
                                    declare
                                       Sz  : constant Natural := Natural'Max (1, TI.Byte_Size);
                                       Aln : constant Natural := Natural'Max (1, TI.Align);
                                       Tmp : constant String  := Next_Reg (Ctx.E, "eprg");
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca.ptr " & Img (Sz) & ", align " & Img (Aln));
                                       Emit_Inst (Ctx.E, "memset " & Tmp & ", 0, " & Img (Sz) & ", align " & Img (Aln));
                                       -- Copy in even for 'out' so discriminants are readable on entry (RM 6.4.1(12))
                                       A95_CG_Expr.Composite.Emit_Copy_Composite
                                         (Ctx, Tmp, LV, PT, Is_Assign => False, Register_Fin => False);
                                       Emit_Inst (Ctx.E, "store.ptr " & Tmp & ", " & FP & ", align 8");
                                       if Is_Mut_Disc then
                                          FIdx := FIdx + 1;
                                          declare
                                             CFP          : constant String := Next_Reg (Ctx.E, "epcfp");
                                             Has_Con_Conv : Boolean := False;
                                             Con_Val      : Unbounded_String;
                                          begin
                                             for CI in 1 .. Natural (Node_Vecs.Length (Conv_Chain)) loop
                                                if Node_Valid (Node_Vecs.Element (Conv_Chain, CI))
                                                  and then not Is_Unconstrained (Node_Vecs.Element (Conv_Chain, CI))
                                                then
                                                   Has_Con_Conv := True;
                                                   exit;
                                                end if;
                                             end loop;
                                             if Has_Con_Conv then
                                                Con_Val := To_Unbounded_String ("1");
                                             else
                                                Con_Val := To_Unbounded_String (Constrained_Flag_For (Inner_Act, LV.Ada_Type));
                                             end if;
                                             Emit_Inst (Ctx.E, CFP & " = field_ptr " & Pkt_Type & ", " & Pkt_R & ", " & Img (FIdx));
                                             Emit_Inst (Ctx.E, "store.i8 " & To_String (Con_Val) & ", " & CFP & ", align 1");
                                          end;
                                       end if;
                                       Out_Copyback_Vecs.Append (Copybacks, (LVal_Ptr         => LV.Reg,
                                           Tmp_Ptr          => To_Unbounded_String (Tmp),
                                           Src_Pir          => TI.Pir_Type,
                                           Src_Type         => PT,
                                           Src_Align        => Aln,
                                           Dst_Pir          => LV.Pir_Type,
                                           Dst_Type         => LV.Ada_Type,
                                           Dst_Align        => Natural'Max (1, LV.Align),
                                           Is_Bitfield      => False,
                                           Bit_Off          => 0,
                                           Bit_Size         => 0,
                                           Field_Span_Bytes => 0,
                                           Is_Bit_Packed    => False,
                                           Bit_Idx_Reg      => Null_Unbounded_String,
                                           Is_Composite_Rep => True,
                                           Conv_Chain       => Conv_Chain));
                                       Handled_RC := True;
                                    end;
                                 end if;
                              end;
                           end if;
                        end if;

                        if not Handled_RC then
                           declare
                              EV : Expr_Val;
                           begin
                              if Is_Out_Or_InOut (Mode) then
                                 EV := Emit_LValue (Ctx, Act);
                              else
                                 EV := Emit_Expr (Ctx, Act, PT);
                              end if;
                              -- RM 9.5.3 / 6.4.1: Check constrained array length & constrained record
                              -- discriminant constraints on entry call actual parameters!
                              if Ctx.Enable_Checks and then Length (EV.Reg) > 0 then
                                 if TI.Kind = TK_Constrained_Array then
                                    declare
                                       ND      : constant Natural := Positive'Max (1, TI.NDims);
                                       Dummy_F : Expr_Val;
                                       Base_P  : constant Node_Id := Full_Type_Decl (Base_Type_Decl (PT));
                                       Is_Con_Arr_Type : constant Boolean :=
                                         Node_Valid (Base_P)
                                         and then Node_Valid (Get_Node (Base_P).C2)
                                         and then Get_Node (Get_Node (Base_P).C2).Def_Kind = A_Type_Definition
                                         and then Get_Node (Get_Node (Base_P).C2).Type_Kind = A_Constrained_Array_Definition;
                                    begin
                                       Dummy_F.Ada_Type := PT;
                                       Dummy_F.NDims    := ND;
                                       A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Dummy_F, EV, ND);
                                       -- RM 4.3.3(28): For a named array aggregate of a constrained array type,
                                       -- non-null aggregate bounds must belong to the index subtype of each dim!
                                       if Is_Con_Arr_Type and then Node_Valid (Act)
                                         and then Get_Node (Act).Elem_Kind = An_Expression
                                         and then Get_Node (Act).Expr_Kind = A_Named_Array_Aggregate
                                       then
                                          for D in 1 .. ND loop
                                             declare
                                                F_Lo, F_Hi : Unbounded_String;
                                                A_Lo, A_Hi : Unbounded_String;
                                                Non_N : constant String := Next_Reg (Ctx.E, "eagn");
                                                BLo   : constant String := Next_Reg (Ctx.E, "eagl");
                                                BHi   : constant String := Next_Reg (Ctx.E, "eagh");
                                                Bad1  : constant String := Next_Reg (Ctx.E, "eagb");
                                                Bad   : constant String := Next_Reg (Ctx.E, "eage");
                                             begin
                                                A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy_F, D, F_Lo, F_Hi);
                                                A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, EV, D, A_Lo, A_Hi);
                                                Emit_Inst (Ctx.E, Non_N & " = cmp_le_s.i64 " & To_String (A_Lo) & ", " & To_String (A_Hi));
                                                Emit_Inst (Ctx.E, BLo & " = cmp_lt_s.i64 " & To_String (A_Lo) & ", " & To_String (F_Lo));
                                                Emit_Inst (Ctx.E, BHi & " = cmp_gt_s.i64 " & To_String (A_Hi) & ", " & To_String (F_Hi));
                                                Emit_Inst (Ctx.E, Bad1 & " = or.i8 " & BLo & ", " & BHi);
                                                Emit_Inst (Ctx.E, Bad & " = and.i8 " & Non_N & ", " & Bad1);
                                                Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                                             end;
                                          end loop;
                                       end if;
                                    end;
                                 elsif TI.Kind = TK_Record and then not Is_Unconstrained (PT) then
                                    declare
                                       DC : constant Node_Id := Find_Disc_Constraint (PT);
                                       Full_R : constant Node_Id := Full_Type_Decl (Base_Type_Decl (PT));
                                    begin
                                       if Node_Valid (DC) and then Node_Valid (Full_R)
                                         and then Has_Known_Discriminants (Full_R)
                                       then
                                          declare
                                             DSlots  : Disc_Slot_Vecs.Vector;
                                             DSize   : Natural;
                                             Assocs  : constant List_Slice := Get_Node (DC).L1;
                                             Pos_Idx : Positive := 1;

                                             procedure Check_One_Disc (Slot : Disc_Slot_Rec; Expr_N : Node_Id) is
                                                DTI  : constant Type_Info := Get_Type_Info (Ctx, Slot.Disc_Type);
                                                DPir : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
                                                DAln : constant Natural := Natural'Max (1, Elem_Storage_Align (DTI));
                                                ExpV : constant Expr_Val := Emit_Expr (Ctx, Expr_N, Slot.Disc_Type);
                                                ExpR : constant String :=
                                                  Emit_Typed_Scalar_Convert
                                                    (Ctx, To_String (ExpV.Reg), ExpV.Ada_Type, To_String (ExpV.Pir_Type),
                                                     Slot.Disc_Type, DPir, Check_Range => False);
                                                ActP : constant String := Next_Reg (Ctx.E, "edcp");
                                                ActV : constant String := Next_Reg (Ctx.E, "edcv");
                                                Bad  : constant String := Next_Reg (Ctx.E, "edcb");
                                             begin
                                                Emit_Inst (Ctx.E, ActP & " = ptr_add.i64 " & To_String (EV.Reg) & ", " & Img (Slot.Byte_Off));
                                                Emit_Inst (Ctx.E, ActV & " = load." & DPir & " " & ActP & ", align " & Img (DAln));
                                                Emit_Inst (Ctx.E, Bad & " = cmp_ne." & DPir & " " & ActV & ", " & ExpR);
                                                Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                                             end Check_One_Disc;
                                          begin
                                             Collect_Disc_Slots (Ctx, Full_R, Use_Fields => True, Slots => DSlots, Tot_Size => DSize);
                                             pragma Unreferenced (DSize);
                                             for AI in 1 .. List_Length (Assocs) loop
                                                declare
                                                   A  : constant Node_Id := List_Item (Assocs, AI);
                                                   AR : constant Node_Rec := Get_Node (A);
                                                begin
                                                   if AR.Elem_Kind = An_Association and then List_Length (AR.L1) > 0 then
                                                      for SI in 1 .. List_Length (AR.L1) loop
                                                         declare
                                                            Sel_Nm : constant String := To_Lower (Name_Text (Get_Node (List_Item (AR.L1, SI)).Name));
                                                         begin
                                                            for K in 1 .. Natural (Disc_Slot_Vecs.Length (DSlots)) loop
                                                               if To_Lower (Name_Text (Get_Node (Disc_Slot_Vecs.Element (DSlots, K).Def_Node).Name)) = Sel_Nm then
                                                                  Check_One_Disc (Disc_Slot_Vecs.Element (DSlots, K), AR.C2);
                                                                  exit;
                                                               end if;
                                                            end loop;
                                                         end;
                                                      end loop;
                                                   else
                                                      declare
                                                         Expr_N : Node_Id := A;
                                                      begin
                                                         if AR.Elem_Kind = An_Association then
                                                            Expr_N := AR.C2;
                                                         end if;
                                                         if Pos_Idx <= Natural (Disc_Slot_Vecs.Length (DSlots)) then
                                                            Check_One_Disc (Disc_Slot_Vecs.Element (DSlots, Pos_Idx), Expr_N);
                                                            Pos_Idx := Pos_Idx + 1;
                                                         end if;
                                                      end;
                                                   end if;
                                                end;
                                             end loop;
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end if;
                              Emit_Inst (Ctx.E, "store.ptr " & To_String (EV.Reg) & ", " & FP & ", align 8");
                              if Is_Mut_Disc then
                                 FIdx := FIdx + 1;
                                 declare
                                    CFP     : constant String := Next_Reg (Ctx.E, "epcfp");
                                    Con_Val : constant String := Constrained_Flag_For (Act, EV.Ada_Type);
                                 begin
                                    Emit_Inst (Ctx.E, CFP & " = field_ptr " & Pkt_Type & ", " & Pkt_R & ", " & Img (FIdx));
                                    Emit_Inst (Ctx.E, "store.i8 " & Con_Val & ", " & CFP & ", align 1");
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  elsif Is_Out_Or_InOut (Mode) then
                     declare
                        Inner_Act  : Node_Id;
                        Conv_Chain : Node_Vecs.Vector;
                     begin
                        A95_CG_Expr.Call.Peel_View_Conversions (Act, Inner_Act, Conv_Chain);
                        declare
                           LV     : constant Expr_Val  := Emit_LValue (Ctx, Inner_Act);
                           LTI    : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                           LPir   : Unbounded_String := LV.Pir_Type;
                           Tmp    : constant String := Next_Reg (Ctx.E, "epot");
                           PTy    : constant String := To_String (TI.Pir_Type);
                           Al     : constant Natural := Natural'Max (1, TI.Align);
                           Dst_Al : constant Natural :=
                             Natural'Max (1, Natural'Min (Natural'Max (1, LV.Align), Natural'Max (1, LTI.Align)));
                        begin
                           if Length (LTI.Pir_Type) > 0 then
                              LPir := LTI.Pir_Type;
                           end if;
                           Emit_Entry_Alloca (Ctx.E, Tmp & " = alloca " & PTy & ", align " & Img (Al));
                           if Mode = An_In_Out_Mode then
                              declare
                                 Cur_V   : Unbounded_String :=
                                   To_Unbounded_String (A95_CG_Expr.Call.Emit_Load_Scalar_From_LValue (Ctx, LV, LTI));
                                 Cur_T   : Node_Id          := LV.Ada_Type;
                                 Cur_Pir : Unbounded_String := LPir;
                              begin
                                 for CI in reverse 1 .. Natural (Node_Vecs.Length (Conv_Chain)) loop
                                    declare
                                       Mid_T  : constant Node_Id   := Node_Vecs.Element (Conv_Chain, CI);
                                       Mid_TI : constant Type_Info := Get_Type_Info (Ctx, Mid_T);
                                       Mid_V  : constant String    := Emit_Typed_Scalar_Convert
                                         (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir),
                                          Mid_T, To_String (Mid_TI.Pir_Type), Check_Range => Ctx.Enable_Checks);
                                    begin
                                       Cur_V   := To_Unbounded_String (Mid_V);
                                       Cur_T   := Mid_T;
                                       Cur_Pir := Mid_TI.Pir_Type;
                                    end;
                                 end loop;
                                 declare
                                    In_V : constant String := Emit_Typed_Scalar_Convert
                                      (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir),
                                       PT, PTy, Check_Range => Ctx.Enable_Checks);
                                 begin
                                    Emit_Inst (Ctx.E, "store." & PTy & " " & In_V & ", " & Tmp & ", align " & Img (Al));
                                 end;
                              end;
                           else
                              Emit_Inst
                                (Ctx.E, "memset " & Tmp & ", 0, " & Img (Natural'Max (1, TI.Byte_Size)) &
                                 ", align " & Img (Al));
                           end if;
                           Emit_Inst (Ctx.E, "store.ptr " & Tmp & ", " & FP & ", align 8");
                           Out_Copyback_Vecs.Append (Copybacks, (LVal_Ptr         => LV.Reg,
                               Tmp_Ptr          => To_Unbounded_String (Tmp),
                               Src_Pir          => TI.Pir_Type,
                               Src_Type         => PT,
                               Src_Align        => Al,
                               Dst_Pir          => LPir,
                               Dst_Type         => LV.Ada_Type,
                               Dst_Align        => Dst_Al,
                               Is_Bitfield      => LV.Is_Bitfield,
                               Bit_Off          => LV.Bit_Off,
                               Bit_Size         => LV.Bit_Size,
                               Field_Span_Bytes => LV.Field_Span_Bytes,
                               Is_Bit_Packed    => LV.Is_Bit_Packed,
                               Bit_Idx_Reg      => LV.Bit_Idx_Reg,
                               Is_Composite_Rep => False,
                               Conv_Chain       => Conv_Chain));
                        end;
                     end;
                  else
                     declare
                        EV  : constant Expr_Val := Emit_Expr (Ctx, Act, PT);
                        PTy : constant String := To_String (TI.Pir_Type);
                        Al  : constant Natural := Natural'Max (1, TI.Align);
                        Val : constant String :=
                          Emit_Typed_Scalar_Convert (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type), PT, PTy);
                     begin
                        Emit_Inst (Ctx.E, "store." & PTy & " " & Val & ", " & FP & ", align " & Img (Al));
                     end;
                  end if;

                  FIdx := FIdx + 1;
               end;
            end loop;
         end;
      end loop;

      Pkt_Out := To_Unbounded_String (Pkt_R);
   end Pack_Entry_Args;

   procedure Emit_Copybacks (Ctx : A95_CG_State.Context; Copybacks : Out_Copyback_Vecs.Vector) is
   begin
      if Is_Terminated (Ctx.E) then
         return;
      end if;
      for CB_Idx in 0 .. Natural (Out_Copyback_Vecs.Length (Copybacks)) - 1 loop
         declare
            CB : constant Out_Copyback := Out_Copyback_Vecs.Element (Copybacks, CB_Idx);
         begin
            if CB.Is_Composite_Rep then
            declare
               Src_EV       : Expr_Val;
               Has_Con_Conv : Boolean := False;
            begin
               for CI in 1 .. Natural (Node_Vecs.Length (CB.Conv_Chain)) loop
                  if Node_Valid (Node_Vecs.Element (CB.Conv_Chain, CI))
                    and then not Is_Unconstrained (Node_Vecs.Element (CB.Conv_Chain, CI))
                  then
                     Has_Con_Conv := True;
                     exit;
                  end if;
               end loop;
               Src_EV.Kind     := EK_Addr;
               Src_EV.Reg      := CB.Tmp_Ptr;
               Src_EV.Ada_Type := CB.Src_Type;
               Src_EV.Pir_Type := CB.Src_Pir;
               Src_EV.Align    := CB.Src_Align;
               A95_CG_Expr.Composite.Emit_Copy_Composite
                 (Ctx, To_String (CB.LVal_Ptr), Src_EV, CB.Dst_Type,
                  Is_Assign => True, Register_Fin => False,
                  Dst_Constrained => Has_Con_Conv);
            end;
         else
            declare
               Src_PTy : constant String := To_String (CB.Src_Pir);
               Raw     : constant String := Next_Reg (Ctx.E, "epcb");
               Cur_V   : Unbounded_String;
               Cur_T   : Node_Id          := CB.Src_Type;
               Cur_Pir : Unbounded_String := CB.Src_Pir;
            begin
               Emit_Inst
                 (Ctx.E, Raw & " = load." & Src_PTy & " " & To_String (CB.Tmp_Ptr) &
                  ", align " & Img (Natural'Max (1, CB.Src_Align)));
               Cur_V := To_Unbounded_String (Raw);
               for CI in 1 .. Natural (Node_Vecs.Length (CB.Conv_Chain)) loop
                  declare
                     Mid_T  : constant Node_Id   := Node_Vecs.Element (CB.Conv_Chain, CI);
                     Mid_TI : constant Type_Info := Get_Type_Info (Ctx, Mid_T);
                     Mid_V  : constant String    := Emit_Typed_Scalar_Convert
                       (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir),
                        Mid_T, To_String (Mid_TI.Pir_Type), Check_Range => Ctx.Enable_Checks);
                  begin
                     Cur_V   := To_Unbounded_String (Mid_V);
                     Cur_T   := Mid_T;
                     Cur_Pir := Mid_TI.Pir_Type;
                  end;
               end loop;
               declare
                  Val : constant String := Emit_Typed_Scalar_Convert
                    (Ctx, To_String (Cur_V), Cur_T, To_String (Cur_Pir),
                     CB.Dst_Type, To_String (CB.Dst_Pir), Check_Range => Ctx.Enable_Checks);
               begin
                  A95_CG_Expr.Call.Emit_Store_Scalar_To_LValue
                    (Ctx           => Ctx,
                     Dst_Addr      => To_String (CB.LVal_Ptr),
                     Dst_Pir       => To_String (CB.Dst_Pir),
                     Dst_Aln       => CB.Dst_Align,
                     Val_Reg       => Val,
                     Is_Bitfield   => CB.Is_Bitfield,
                     Bit_Off       => CB.Bit_Off,
                     Bit_Size      => CB.Bit_Size,
                     Span_Bytes    => CB.Field_Span_Bytes,
                     Is_Bit_Packed => CB.Is_Bit_Packed,
                     Bit_Idx_Reg   => To_String (CB.Bit_Idx_Reg));
               end;
            end;
         end if;
         end;
      end loop;
   end Emit_Copybacks;

   -- Core accept body emission (shared by standalone accept and selective accept)
   procedure Emit_Accept_Core
     (Ctx      : A95_CG_State.Context;
      Stmt     : Node_Id;
      Self_Reg : String;
      Pkt_Reg  : String;
      Call_Reg : String)
   is
      SRec      : constant Node_Rec := Get_Node (Stmt);
      EI        : Entry_CG_Info;
      Found_EI  : Boolean := False;
      Body_Stms : constant List_Slice := SRec.L2;
      Body_Hdls : constant List_Slice := SRec.L3;
      Acc_After : constant String := Next_Label (Ctx.E, "acc_aft");
   begin
      Find_Entry_Info (Ctx, SRec.C1, EI, Found_EI);
      if Found_EI and then EI.Has_Params then
         Bind_Entry_Params_From_Packet (Ctx, SRec.L1, To_String (EI.Pkt_Type), Pkt_Reg);
      end if;

      Accept_Ctx_Vecs.Append (Accept_Ctx_Stack, (Self_Reg      => To_Unbounded_String (Self_Reg),
          Call_Reg      => To_Unbounded_String (Call_Reg),
          Exit_Lbl      => To_Unbounded_String (Acc_After),
          Cleanup_Depth => Cleanup_Depth (Ctx)));

      if List_Length (Body_Stms) > 0 then
         declare
            Acc_Hdl  : constant String := Next_Label (Ctx.E, "acc_hdl");
            Acc_Done : constant String := Next_Label (Ctx.E, "acc_ok");
            Acc_Esc  : constant String := Next_Label (Ctx.E, "acc_esc");
            AExn     : constant String := Next_Reg (Ctx.E, "aexn");
            Has_Hdls : constant Boolean := List_Length (Body_Hdls) > 0;
            Try_Hdl  : constant String := A95_Containers.Sel_Str (Has_Hdls, Acc_Hdl, Acc_Esc);
         begin
            Loop_Vecs.Append (Ctx.Loops, (Loop_Node     => Stmt,
                Exit_Label    => To_Unbounded_String (Acc_Done),
                Cleanup_Depth => Cleanup_Depth (Ctx)));
            Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Try_Hdl),
                Current_Exn   => Null_Unbounded_String,
                In_Handler    => False,
                Cleanup_Depth => Cleanup_Depth (Ctx)));

            Emit_Stmt_List (Ctx, Body_Stms);
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & Acc_Done);
            end if;
            Handler_Vecs.Delete_Last (Ctx.Handlers);

            if Has_Hdls then
               -- If exception escapes accept handlers, notify caller and re-raise in acceptor
               Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Acc_Esc),
                   Current_Exn   => Null_Unbounded_String,
                   In_Handler    => False,
                   Cleanup_Depth => Cleanup_Depth (Ctx)));
               Emit_Exception_Handlers (Ctx, Body_Hdls, Acc_Hdl, Acc_Done);
               Handler_Vecs.Delete_Last (Ctx.Handlers);
            end if;
            Loop_Vecs.Delete_Last (Ctx.Loops);

            Emit_Label (Ctx.E, Acc_Esc, AExn & ": ptr");
            Emit_Call_Or_Invoke (Ctx, "@__ada_accept_end",
              Self_Reg & ", " & Call_Reg & ", " & AExn, Nounwind => True);
            Emit_Raise_Occurrence (Ctx, AExn);

            Emit_Label (Ctx.E, Acc_Done);
         end;
      end if;

      Accept_Ctx_Vecs.Delete_Last (Accept_Ctx_Stack);

      if not Is_Terminated (Ctx.E) then
         Emit_Call_Or_Invoke (Ctx, "@__ada_accept_end",
           Self_Reg & ", " & Call_Reg & ", null", Nounwind => True);
         Emit_Term (Ctx.E, "jmp " & Acc_After);
      end if;
      Emit_Label (Ctx.E, Acc_After);
      -- RM 9.8(5): Leaving an accept statement is an abort completion point
      Emit_Call_Or_Invoke (Ctx, "@__ada_atc_check", "", Nounwind => False);
   end Emit_Accept_Core;

   -- =========================================================================
   -- Tasks: Register, Body, Create
   -- =========================================================================

   procedure Register_Task_Spec (Ctx : A95_CG_State.Context; Decl : Node_Id; Parent_Sub : Node_Id) is
      TDecl        : constant Node_Id := Resolve_Task_Decl (Decl);
      TDef         : Node_Id;
      Info         : Task_CG_Info;
      Next_Idx     : Natural := 0;
      Task_Has_Dyn : Boolean := False;
      LPfx         : constant String := A95_Containers.Sel_Str (Node_Valid (Parent_Sub), "", "export ");

      procedure Scan_Task_Items (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               It   : constant Node_Id := List_Item (Items, I);
               IRec : constant Node_Rec := Get_Node (It);
            begin
               if IRec.Elem_Kind = A_Declaration and then IRec.Decl_Kind = An_Entry_Declaration then
                  declare
                     EI        : Entry_CG_Info;
                     DE        : Dyn_Entry_Rec;
                     Count     : Natural := 1;
                     Is_Stat   : Boolean := True;
                     DN        : constant Node_Id := First_Def_Name (It);
                  begin
                     EI.Owner_Node   := TDecl;
                     EI.Is_Protected := False;
                     EI.Base_Idx     := Next_Idx;
                     if Task_Has_Dyn then
                        DE.Has_Dyn_Base := True;
                        DE.Base_Sym     := To_Unbounded_String (Mangle_Name (Ctx, It, "ada_efbs"));
                        Add_Global_Decl (Ctx.E, To_String (DE.Base_Sym),
                          LPfx & To_String (DE.Base_Sym) & " = global i64 = 0, align 8");
                     end if;
                     if Node_Valid (IRec.C1) then
                        EI.Is_Family := True;
                        Try_Get_Entry_Family_Bounds (Ctx, IRec.C1, EI.Fam_Lo, EI.Fam_Hi, Is_Stat);
                        if Is_Stat then
                           if EI.Fam_Hi >= EI.Fam_Lo then
                              if EI.Fam_Lo > Integer_64'Last - 65535
                                or else EI.Fam_Hi <= EI.Fam_Lo + 65535
                              then
                                 Count := Natural (EI.Fam_Hi - EI.Fam_Lo + 1);
                              else
                                 Count := 65536;
                              end if;
                           else
                              Count := 0;
                           end if;
                        else
                           Task_Has_Dyn     := True;
                           DE.Is_Dyn_Bounds := True;
                           DE.Lo_Sym        := To_Unbounded_String (Mangle_Name (Ctx, It, "ada_eflo"));
                           DE.Hi_Sym        := To_Unbounded_String (Mangle_Name (Ctx, It, "ada_efhi"));
                           Add_Global_Decl (Ctx.E, To_String (DE.Lo_Sym),
                             LPfx & To_String (DE.Lo_Sym) & " = global i64 = 0, align 8");
                           Add_Global_Decl (Ctx.E, To_String (DE.Hi_Sym),
                             LPfx & To_String (DE.Hi_Sym) & " = global i64 = 0, align 8");
                           Count := 1;
                        end if;
                     end if;
                     if DE.Is_Dyn_Bounds or else DE.Has_Dyn_Base then
                        Dyn_Entry_Maps.Include (Dyn_Entry_Map, It, DE);
                        if Node_Valid (DN) then
                           Dyn_Entry_Maps.Include (Dyn_Entry_Map, DN, DE);
                        end if;
                     end if;
                     Build_Entry_Packet_Type (Ctx, It, EI.Pkt_Type, EI.Has_Params);
                     Entry_CG_Maps.Include (Ctx.Entries, It, EI);
                     if Node_Valid (DN) then
                        Entry_CG_Maps.Include (Ctx.Entries, DN, EI);
                     end if;
                     Next_Idx := Next_Idx + Count;
                  end;
               elsif IRec.Elem_Kind = A_Pragma then
                  if IRec.Pragma_Kind = A_Priority_Pragma and then List_Length (IRec.L1) >= 1 then
                     declare
                        Arg : constant Node_Id := Get_Node (List_Item (IRec.L1, 1)).C2;
                     begin
                        Info.Priority := Integer (Static_I64 (Ctx, Arg, 0));
                     end;
                  elsif IRec.Pragma_Kind = A_Storage_Size_Pragma and then List_Length (IRec.L1) >= 1 then
                     declare
                        Arg : constant Node_Id := Get_Node (List_Item (IRec.L1, 1)).C2;
                     begin
                        Info.Stack_Bytes := Static_I64 (Ctx, Arg, 0);
                     end;
                  end if;
               end if;
            end;
         end loop;
      end Scan_Task_Items;

      procedure Emit_Freeze_Dyn_Families is
         DT       : Dyn_Task_Rec := Dyn_Task_Maps.Element (Dyn_Task_Map, TDecl);
         Cur_Base : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i64", "efcb"));

         procedure Elab_Items (Items : List_Slice) is
         begin
            for I in 1 .. List_Length (Items) loop
               declare
                  It   : constant Node_Id := List_Item (Items, I);
                  IRec : constant Node_Rec := Get_Node (It);
               begin
                  if IRec.Elem_Kind = A_Declaration and then IRec.Decl_Kind = An_Entry_Declaration then
                     declare
                        Has_DE : Boolean := False;
                        DE     : Dyn_Entry_Rec;
                        EI     : constant Entry_CG_Info := Entry_CG_Maps.Element (Ctx.Entries, It);
                     begin
                        Find_Dyn_Entry (It, DE, Has_DE);
                        if Has_DE and then DE.Has_Dyn_Base then
                           declare
                              BA : constant String := Next_Reg (Ctx.E, "efba");
                           begin
                              Emit_Inst (Ctx.E, BA & " = addr " & To_String (DE.Base_Sym));
                              Emit_Inst (Ctx.E, "store.i64 " & To_String (Cur_Base) & ", " & BA & ", align 8");
                           end;
                        end if;
                        if EI.Is_Family then
                           declare
                              Lo64 : Unbounded_String;
                              Hi64 : Unbounded_String;
                              LGe  : constant String := Next_Reg (Ctx.E, "efge");
                              LDif : constant String := Next_Reg (Ctx.E, "efdf");
                              LLen : constant String := Next_Reg (Ctx.E, "efln");
                              Cnt  : constant String := Next_Reg (Ctx.E, "efcn");
                              Nxt  : constant String := Next_Reg (Ctx.E, "efnb");
                           begin
                              if Has_DE and then DE.Is_Dyn_Bounds then
                                 declare
                                    RTy     : Unbounded_String;
                                    Lo_R    : Unbounded_String;
                                    Hi_R    : Unbounded_String;
                                    Rng_T   : Node_Id := Get_Node (IRec.C1).Sem_Type;
                                    Rng_Uns : Boolean := False;
                                    LA      : constant String := Next_Reg (Ctx.E, "efla");
                                    HA      : constant String := Next_Reg (Ctx.E, "efha");
                                 begin
                                    if not Node_Valid (Rng_T)
                                      and then Get_Node (IRec.C1).Disc_Range_Kind = A_Discrete_Subtype_Indication
                                      and then Node_Valid (Get_Node (IRec.C1).C1)
                                    then
                                       Rng_T := Get_Node (Get_Node (IRec.C1).C1).Sem_Type;
                                       if not Node_Valid (Rng_T)
                                         and then Node_Valid (Get_Node (Get_Node (IRec.C1).C1).Sem_Def)
                                       then
                                          Rng_T := Decl_Of_Def_Name (Get_Node (Get_Node (IRec.C1).C1).Sem_Def);
                                       end if;
                                    elsif not Node_Valid (Rng_T) and then Node_Valid (Get_Node (IRec.C1).C1) then
                                       Rng_T := Get_Node (Get_Node (IRec.C1).C1).Sem_Type;
                                    end if;
                                    if Node_Valid (Rng_T) then
                                       Rng_Uns := Get_Type_Info (Ctx, Rng_T).Is_Unsigned;
                                    end if;
                                    Emit_Discrete_Range (Ctx, IRec.C1, RTy, Lo_R, Hi_R);
                                    Lo64 := To_Unbounded_String
                                      (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (RTy), Rng_Uns));
                                    Hi64 := To_Unbounded_String
                                      (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (RTy), Rng_Uns));
                                    -- RM 3.5(4): If discrete subtype indication has an explicit range
                                    -- constraint, check non-null range lies within the subtype mark bounds!
                                    if Ctx.Enable_Checks
                                      and then Get_Node (IRec.C1).Disc_Range_Kind = A_Discrete_Subtype_Indication
                                      and then Node_Valid (Get_Node (IRec.C1).C1)
                                      and then Node_Valid (Get_Node (IRec.C1).C2)
                                    then
                                       declare
                                          Mark_N  : constant Node_Id := Get_Node (IRec.C1).C1;
                                          Sub_T   : Node_Id := Get_Node (Mark_N).Sem_Type;
                                          Sub_Uns : Boolean := False;
                                          STy     : Unbounded_String;
                                          SLo_R   : Unbounded_String;
                                          SHi_R   : Unbounded_String;
                                          SLo64   : Unbounded_String;
                                          SHi64   : Unbounded_String;
                                          Non_N   : constant String := Next_Reg (Ctx.E, "efnn");
                                          BLo     : constant String := Next_Reg (Ctx.E, "efcl");
                                          BHi     : constant String := Next_Reg (Ctx.E, "efch");
                                          Bad1    : constant String := Next_Reg (Ctx.E, "efcb");
                                          Bad     : constant String := Next_Reg (Ctx.E, "efce");
                                       begin
                                          if not Node_Valid (Sub_T) and then Node_Valid (Get_Node (Mark_N).Sem_Def) then
                                             Sub_T := Decl_Of_Def_Name (Get_Node (Mark_N).Sem_Def);
                                          end if;
                                          if Node_Valid (Sub_T) then
                                             Sub_Uns := Get_Type_Info (Ctx, Sub_T).Is_Unsigned;
                                             Emit_Type_Bounds (Ctx, Sub_T, STy, SLo_R, SHi_R);
                                             SLo64 := To_Unbounded_String
                                               (Emit_Widen_To_I64 (Ctx, To_String (SLo_R), To_String (STy), Sub_Uns));
                                             SHi64 := To_Unbounded_String
                                               (Emit_Widen_To_I64 (Ctx, To_String (SHi_R), To_String (STy), Sub_Uns));
                                             Emit_Inst (Ctx.E, Non_N & " = cmp_le_s.i64 " & To_String (Lo64) & ", " & To_String (Hi64));
                                             Emit_Inst (Ctx.E, BLo & " = cmp_lt_s.i64 " & To_String (Lo64) & ", " & To_String (SLo64));
                                             Emit_Inst (Ctx.E, BHi & " = cmp_gt_s.i64 " & To_String (Hi64) & ", " & To_String (SHi64));
                                             Emit_Inst (Ctx.E, Bad1 & " = or.i8 " & BLo & ", " & BHi);
                                             Emit_Inst (Ctx.E, Bad & " = and.i8 " & Non_N & ", " & Bad1);
                                             Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                                          end if;
                                       end;
                                    end if;
                                    Emit_Inst (Ctx.E, LA & " = addr " & To_String (DE.Lo_Sym));
                                    Emit_Inst (Ctx.E, "store.i64 " & To_String (Lo64) & ", " & LA & ", align 8");
                                    Emit_Inst (Ctx.E, HA & " = addr " & To_String (DE.Hi_Sym));
                                    Emit_Inst (Ctx.E, "store.i64 " & To_String (Hi64) & ", " & HA & ", align 8");
                                 end;
                              else
                                 Lo64 := To_Unbounded_String (Emit_Int_Const (Ctx, EI.Fam_Lo, "i64", "efsl"));
                                 Hi64 := To_Unbounded_String (Emit_Int_Const (Ctx, EI.Fam_Hi, "i64", "efsh"));
                              end if;
                              Emit_Inst (Ctx.E, LGe & " = cmp_ge_s.i64 " & To_String (Hi64) & ", " & To_String (Lo64));
                              Emit_Inst (Ctx.E, LDif & " = sub.i64 " & To_String (Hi64) & ", " & To_String (Lo64));
                              Emit_Inst (Ctx.E, LLen & " = add.i64 " & LDif & ", 1");
                              Emit_Inst (Ctx.E, Cnt & " = select.i64 " & LGe & ", " & LLen & ", 0");
                              Emit_Inst (Ctx.E, Nxt & " = add.i64 " & To_String (Cur_Base) & ", " & Cnt);
                              Cur_Base := To_Unbounded_String (Nxt);
                           end;
                        else
                           declare
                              Nxt : constant String := Next_Reg (Ctx.E, "efnb");
                           begin
                              Emit_Inst (Ctx.E, Nxt & " = add.i64 " & To_String (Cur_Base) & ", 1");
                              Cur_Base := To_Unbounded_String (Nxt);
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end Elab_Items;
      begin
         TDef := Task_Def_Of (TDecl);
         if Node_Valid (TDef) then
            Elab_Items (Get_Node (TDef).L1);
            Elab_Items (Get_Node (TDef).L2);
         end if;
         declare
            NE32 : constant String := Next_Reg (Ctx.E, "efne");
            NEA  : constant String := Next_Reg (Ctx.E, "efna");
         begin
            Emit_Inst (Ctx.E, NE32 & " = trunc.i32 " & To_String (Cur_Base));
            Emit_Inst (Ctx.E, NEA & " = addr " & To_String (DT.NE_Sym));
            Emit_Inst (Ctx.E, "store.i32 " & NE32 & ", " & NEA & ", align 4");
         end;
         DT.Elab_Done := True;
         Dyn_Task_Maps.Include (Dyn_Task_Map, TDecl, DT);
      end Emit_Freeze_Dyn_Families;
   begin
      if not Node_Valid (TDecl) then
         return;
      end if;
      if Task_CG_Maps.Contains (Ctx.Tasks, TDecl) then
         if Dyn_Task_Maps.Contains (Dyn_Task_Map, TDecl)
           and then not Dyn_Task_Maps.Element (Dyn_Task_Map, TDecl).Elab_Done
           and then not Is_Terminated (Ctx.E)
         then
            Emit_Freeze_Dyn_Families;
         end if;
         -- Arm local task type ABE flag at declaration elaboration point (with recursive save/restore)
         if Ctx.Enable_Checks
           and then Get_Node (TDecl).Decl_Kind = A_Task_Type_Declaration
           and then Node_Valid (Parent_Sub)
           and then not Is_Terminated (Ctx.E)
         then
            Ensure_Master_Runs_First_On_Unwind (Ctx);
            declare
               FSym_U : Unbounded_String;
            begin
               if Node_Str_Maps.Contains (Task_Elab_Flags, TDecl) then
                  FSym_U := Node_Str_Maps.Element (Task_Elab_Flags, TDecl);
               else
                  FSym_U := To_Unbounded_String (Mangle_Name (Ctx, TDecl, "ada_tef"));
               end if;
               declare
                  FSym : constant String := To_String (FSym_U);
                  Save : constant String := Next_Reg (Ctx.E, "tefs");
                  FA   : constant String := Next_Reg (Ctx.E, "tefa");
                  OldV : constant String := Next_Reg (Ctx.E, "tefo");
               begin
                  if not Node_Str_Maps.Contains (Task_Elab_Flags, TDecl) then
                     Add_Global_Decl (Ctx.E, FSym, FSym & " = global i8 = 0, align 1");
                     Node_Str_Maps.Include (Task_Elab_Flags, TDecl, To_Unbounded_String (FSym));
                  end if;
                  if Length (Ctx.Cur_Task_Reg) > 0 then
                     -- Inside a task body, concurrent activations share the global symbol;
                     -- use a per-activation frame-local i8 flag and never reset the global.
                     declare
                        Loc : constant String := Next_Reg (Ctx.E, "tefl");
                     begin
                        Emit_Entry_Alloca (Ctx.E, Loc & " = alloca i8, align 1");
                        Emit_Inst (Ctx.E, "store.i8 0, " & Loc & ", align 1");
                        Node_Str_Maps.Include (Task_Local_Elab_Flags, TDecl, To_Unbounded_String (Loc));
                     end;
                  else
                     Emit_Entry_Alloca (Ctx.E, Save & " = alloca i8, align 1");
                     Emit_Entry_Alloca (Ctx.E, "store.i8 2, " & Save & ", align 1");
                     Emit_Inst (Ctx.E, FA & " = addr " & FSym);
                     Emit_Inst (Ctx.E, OldV & " = load.i8 " & FA & ", align 1");
                     Emit_Inst (Ctx.E, "store.i8 " & OldV & ", " & Save & ", align 1");
                     Emit_Inst (Ctx.E, "store.i8 0, " & FA & ", align 1");
                     -- Insert ABE flag restore BELOW the enclosing scope's CK_Master so
                     -- @__ada_master_leave waits for all dependent tasks to finish BEFORE
                     -- resetting the ABE flag back to 0 (prevents spurious Program_Error in
                     -- dependent tasks calling `new Task_Type` after master reaches `end;`)!
                     declare
                        Entry_C : constant Cleanup_Entry :=
                          (Kind => CK_Fin_List, Reg => To_Unbounded_String ("__elab:" & FSym & "=" & Save));
                        Inserted : Boolean := False;
                     begin
                        if Length (Ctx.Cur_Master_Reg) > 0 and then not Cleanup_Vecs.Is_Empty (Ctx.Cleanups) then
                           for CI in reverse 0 .. Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) - 1 loop
                              if Cleanup_Vecs.Element (Ctx.Cleanups, CI).Kind = CK_Master
                                and then Cleanup_Vecs.Element (Ctx.Cleanups, CI).Reg = Ctx.Cur_Master_Reg
                              then
                                 Cleanup_Vecs.Insert (Ctx.Cleanups, Before => CI, Item => Entry_C);
                                 Inserted := True;
                                 exit;
                              end if;
                           end loop;
                        end if;
                        if not Inserted then
                           Cleanup_Vecs.Append (Ctx.Cleanups, Entry_C);
                        end if;
                     end;
                  end if;
               end;
            end;
         end if;
         return;
      end if;

      Info.Body_Fn     := To_Unbounded_String (Mangle_Name (Ctx, TDecl, "ada_task"));
      Info.Parent_Subp := Parent_Sub;
      Info.Needs_SL    := Node_Valid (Parent_Sub);

      TDef := Task_Def_Of (TDecl);
      if Node_Valid (TDef) then
         Scan_Task_Items (Get_Node (TDef).L1);
         Scan_Task_Items (Get_Node (TDef).L2);
      end if;
      Info.Num_Entries := Next_Idx;

      if Task_Has_Dyn then
         declare
            NESym : constant String := Mangle_Name (Ctx, TDecl, "ada_tne");
         begin
            Add_Global_Decl (Ctx.E, NESym, LPfx & NESym & " = global i32 = 0, align 4");
            Dyn_Task_Maps.Include (Dyn_Task_Map, TDecl, (NE_Sym => To_Unbounded_String (NESym), Elab_Done => False));
         end;
      end if;

      Task_CG_Maps.Include (Ctx.Tasks, TDecl, Info);
      declare
         DN : constant Node_Id := First_Def_Name (TDecl);
      begin
         if Node_Valid (DN) then
            Task_CG_Maps.Include (Ctx.Tasks, DN, Info);
         end if;
      end;
   end Register_Task_Spec;

   procedure Emit_Task_Body (Ctx : A95_CG_State.Context; Body_Node : Node_Id) is
      BRec          : constant Node_Rec := Get_Node (Body_Node);
      Orig_Spec     : constant Node_Id := BRec.Sem_Decl;
      Spec          : Node_Id := Orig_Spec;
      Snap          : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
      Saved_Labels  : constant Node_Int_Maps.Map := Ctx.Label_Cleanups;
      Saved_Dyn_Lo  : constant Node_Str_Maps.Map := Ctx.Dyn_Sub_Lo;
      Saved_Dyn_Hi  : constant Node_Str_Maps.Map := Ctx.Dyn_Sub_Hi;
      Saved_Cons    : Node_Str_Maps.Map;
      Saved_Self_Vs : Var_Maps.Map;
      Added_Self_Ks : Node_Vecs.Vector;
      Saved         : Func_Buffer;
      TInfo         : Task_CG_Info;
      L_Unw         : Unbounded_String;
      L_Done        : Unbounded_String;

      procedure Bind_Self_Key (K : Node_Id; SVI : Var_Info) is
      begin
         if not Node_Valid (K) then
            return;
         end if;
         if Var_Maps.Contains (Ctx.Vars, K) then
            if not Var_Maps.Contains (Saved_Self_Vs, K) then
               Var_Maps.Include (Saved_Self_Vs, K, Var_Maps.Element (Ctx.Vars, K));
            end if;
         else
            Node_Vecs.Append (Added_Self_Ks, K);
         end if;
         Var_Maps.Include (Ctx.Vars, K, SVI);
      end Bind_Self_Key;
   begin
      if not Node_Valid (Spec) then
         Spec := Body_Node;
      end if;
      Spec := Resolve_Task_Decl (Spec);
      if not Task_CG_Maps.Contains (Ctx.Tasks, Spec) then
         Register_Task_Spec (Ctx, Spec, Ctx.Cur_Subp_Node);
      end if;
      TInfo := Task_CG_Maps.Element (Ctx.Tasks, Spec);

      Reset_Subp_State (Ctx);
      Node_Int_Maps.Clear (Ctx.Label_Cleanups);
      Begin_Func (Ctx.E, Saved,
        "export func " & To_String (TInfo.Body_Fn) & "(%__env: ptr, %__self: ptr) -> void cc ""c""");

      Ctx.Cur_Subp_Node := Body_Node;
      Ctx.Cur_Task_Reg  := To_Unbounded_String ("%__self");
      Ctx.Cur_SL_Reg    := To_Unbounded_String ("%__env");
      Ctx.Cur_Is_Func   := False;

      -- Register a Subp_Info for the task body so static links from nested subprograms walk cleanly
      declare
         TSI : Subp_Info;
      begin
         TSI.Decl_Node   := Body_Node;
         TSI.Pir_Name    := TInfo.Body_Fn;
         TSI.Parent_Subp := TInfo.Parent_Subp;
         TSI.Needs_SL    := TInfo.Needs_SL;
         Subp_Maps.Include (Ctx.Subps, Body_Node, TSI);
      end;

      -- Preload captured outer Constrained_Reg flags and dynamic subtype bounds into task entry block
      declare
         Var_Keys : Node_Vecs.Vector;
      begin
         declare
            C : Var_Maps.Cursor := Var_Maps.First (Ctx.Vars);
         begin
            while Var_Maps.Has_Element (C) loop
            declare
               K  : constant Node_Id := Var_Maps.Key (C);
               VI : constant Var_Info := Var_Maps.Element (C);
            begin
               if Length (VI.Constrained_Reg) > 0
                 and then Node_Valid (VI.Owner_Subp)
                 and then VI.Owner_Subp /= Body_Node
               then
                  Node_Vecs.Append (Var_Keys, K);
               end if;
            end;
                        Var_Maps.Next (C);
            end loop;
         end;
         for VI_Idx in 1 .. Natural (Node_Vecs.Length (Var_Keys)) loop
            declare
               K  : constant Node_Id := Node_Vecs.Element (Var_Keys, VI_Idx);
               VI : Var_Info := Var_Maps.Element (Ctx.Vars, K);
            begin
               Node_Str_Maps.Include (Saved_Cons, K, VI.Constrained_Reg);
               if TInfo.Needs_SL and then VI.Captured_Slot > 0
                 and then Subp_Maps.Contains (Ctx.Subps, VI.Owner_Subp)
                 and then Length (Subp_Maps.Element (Ctx.Subps, VI.Owner_Subp).Frame_Type) > 0
               then
                  declare
                     OInfo : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, VI.Owner_Subp);
                     F_Ptr : constant String := Emit_Static_Link_To (Ctx, VI.Owner_Subp);
                     FP    : constant String := Next_Reg (Ctx.E, "tcapcf");
                     CP    : constant String := Next_Reg (Ctx.E, "tcapcp");
                     CV    : constant String := Next_Reg (Ctx.E, "tcapcon");
                  begin
                     Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (OInfo.Frame_Type) & ", "
                       & F_Ptr & ", " & Img (VI.Captured_Slot + 1));
                     Emit_Inst (Ctx.E, CP & " = load.ptr " & FP & ", align 8");
                     Emit_Inst (Ctx.E, CV & " = load.i8 " & CP & ", align 1");
                     VI.Constrained_Reg := To_Unbounded_String (CV);
                     Var_Maps.Include (Ctx.Vars, K, VI);
                  end;
               else
                  VI.Constrained_Reg := Null_Unbounded_String;
                  Var_Maps.Include (Ctx.Vars, K, VI);
               end if;
            end;
         end loop;
      end;

      Node_Str_Maps.Clear (Ctx.Dyn_Sub_Lo);
      Node_Str_Maps.Clear (Ctx.Dyn_Sub_Hi);
      declare
         C : Node_Str_Maps.Cursor := Node_Str_Maps.First (Saved_Dyn_Lo);
      begin
         while Node_Str_Maps.Has_Element (C) loop
         declare
            K    : constant Node_Id := Node_Str_Maps.Key (C);
            BKey : Node_Id := Nil_Node_Id;
         begin
            if Node_Str_Maps.Contains (Saved_Dyn_Hi, K) then
               if Var_Maps.Contains (Ctx.Vars, K)
                 and then ((Get_Node (K).Elem_Kind = A_Definition or else Get_Node (K).Elem_Kind = An_Association or else Get_Node (K).Elem_Kind = An_Expression)
                           or else Get_Node (K).Decl_Kind = A_Subtype_Declaration
                           or else (Get_Node (K).Elem_Kind = A_Defining_Name
                                    and then Node_Valid (Decl_Of_Def_Name (K))
                                    and then Get_Node (Decl_Of_Def_Name (K)).Decl_Kind = A_Subtype_Declaration))
               then
                  BKey := K;
               elsif Get_Node (K).Elem_Kind = A_Defining_Name then
                  declare
                     PD : constant Node_Id := Decl_Of_Def_Name (K);
                  begin
                     if Node_Valid (PD) and then Node_Valid (Get_Node (PD).C1)
                       and then Var_Maps.Contains (Ctx.Vars, Get_Node (PD).C1)
                     then
                        BKey := Get_Node (PD).C1;
                     end if;
                  end;
               end if;
               if Node_Valid (BKey) then
                  declare
                     BVI      : constant Var_Info := Var_Maps.Element (Ctx.Vars, BKey);
                     Can_Load : constant Boolean :=
                       BVI.Kind = VK_Global
                       or else (TInfo.Needs_SL
                                and then Node_Valid (BVI.Owner_Subp)
                                and then BVI.Owner_Subp /= Body_Node
                                and then BVI.Captured_Slot > 0
                                and then Subp_Maps.Contains (Ctx.Subps, BVI.Owner_Subp));
                  begin
                     if Can_Load and then Length (BVI.Pir_Type) > 0 then
                        declare
                           PTy : constant String := To_String (BVI.Pir_Type);
                           Aln : constant Natural := Natural'Max (1, BVI.Align);
                           BP  : constant String := Emit_Var_Addr (Ctx, BVI);
                           P0  : constant String := Next_Reg (Ctx.E, "tdsp0");
                           P1  : constant String := Next_Reg (Ctx.E, "tdsp1");
                           LoV : constant String := Next_Reg (Ctx.E, "tdslo");
                           HiV : constant String := Next_Reg (Ctx.E, "tdshi");
                        begin
                           Emit_Inst (Ctx.E, P0 & " = elem_ptr " & PTy & ", " & BP & ", 0");
                           Emit_Inst (Ctx.E, LoV & " = load." & PTy & " " & P0 & ", align " & Img (Aln));
                           Emit_Inst (Ctx.E, P1 & " = elem_ptr " & PTy & ", " & BP & ", 1");
                           Emit_Inst (Ctx.E, HiV & " = load." & PTy & " " & P1 & ", align " & Img (Aln));
                           Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, K, To_Unbounded_String (LoV));
                           Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, K, To_Unbounded_String (HiV));
                        end;
                     end if;
                  end;
               end if;
            end if;
         end;
                  Node_Str_Maps.Next (C);
         end loop;
      end;

      -- Prepare task body capture frame if task body contains nested subprograms/generics/tasks/protected units
      if Decl_List_Has_Nested_Capturers (BRec.L2)
        or else Stmts_Have_Nested_Capturers (BRec.L3)
        or else Handlers_Have_Nested_Capturers (BRec.L4)
      then
         declare
            Slot_Cnt : Natural := 0;

            procedure Add_Slot (DN : Node_Id; Decl_N : Node_Id := Nil_Node_Id) is
            begin
               if Node_Valid (DN) and then not Node_Int_Maps.Contains (Ctx.Cur_Frame_Slots, DN) then
                  Slot_Cnt := Slot_Cnt + 1;
                  Node_Int_Maps.Include (Ctx.Cur_Frame_Slots, DN, Slot_Cnt);
                  if Node_Valid (Decl_N) and then not Node_Int_Maps.Contains (Ctx.Cur_Frame_Slots, Decl_N) then
                     Node_Int_Maps.Include (Ctx.Cur_Frame_Slots, Decl_N, Slot_Cnt);
                  end if;
               elsif Node_Valid (Decl_N) and then not Node_Int_Maps.Contains (Ctx.Cur_Frame_Slots, Decl_N) then
                  Slot_Cnt := Slot_Cnt + 1;
                  Node_Int_Maps.Include (Ctx.Cur_Frame_Slots, Decl_N, Slot_Cnt);
               end if;
            end Add_Slot;

            procedure Scan_Decl (D : Node_Id);
            procedure Scan_Stmts (Stmts : List_Slice);

            procedure Scan_List (Items : List_Slice) is
            begin
               for I in 1 .. List_Length (Items) loop
                  Scan_Decl (List_Item (Items, I));
               end loop;
            end Scan_List;

            procedure Scan_Handlers (Handlers : List_Slice) is
            begin
               for I in 1 .. List_Length (Handlers) loop
                  declare
                     HR : constant Node_Rec := Get_Node (List_Item (Handlers, I));
                  begin
                     if Node_Valid (HR.C1) then
                        Add_Slot (First_Def_Name (HR.C1), HR.C1);
                     end if;
                     Scan_Stmts (HR.L2);
                  end;
               end loop;
            end Scan_Handlers;

            procedure Scan_Stmts (Stmts : List_Slice) is
            begin
               for I in 1 .. List_Length (Stmts) loop
                  declare
                     SR : constant Node_Rec := Get_Node (List_Item (Stmts, I));
                  begin
                     if SR.Elem_Kind = A_Statement then
                        case SR.Stmt_Kind is
                           when A_Block_Statement =>
                              Scan_List (SR.L1);
                              Scan_Stmts (SR.L2);
                              Scan_Handlers (SR.L3);
                           when An_If_Statement =>
                              for P in 1 .. List_Length (SR.L1) loop
                                 Scan_Stmts (Get_Node (List_Item (SR.L1, P)).L1);
                              end loop;
                           when A_Case_Statement =>
                              for P in 1 .. List_Length (SR.L1) loop
                                 Scan_Stmts (Get_Node (List_Item (SR.L1, P)).L2);
                              end loop;
                           when A_For_Loop_Statement =>
                              if Node_Valid (SR.C2) then
                                 Add_Slot (First_Def_Name (SR.C2), SR.C2);
                              end if;
                              Scan_Stmts (SR.L1);
                           when A_Loop_Statement | A_While_Loop_Statement =>
                              Scan_Stmts (SR.L1);
                           when An_Accept_Statement =>
                              for AI in 1 .. List_Length (SR.L1) loop
                                 declare
                                    PS   : constant Node_Id := List_Item (SR.L1, AI);
                                    PRec : constant Node_Rec := Get_Node (PS);
                                 begin
                                    for AJ in 1 .. List_Length (PRec.L1) loop
                                       declare
                                          ADN : constant Node_Id := List_Item (PRec.L1, AJ);
                                          APT : constant Node_Id := Param_Ada_Type (PS, ADN);
                                          ATI : constant Type_Info := Get_Type_Info (Ctx, APT);
                                       begin
                                          Add_Slot (ADN);
                                          if Is_Out_Or_InOut (PRec.Mode_Kind)
                                            and then ATI.Kind = TK_Record
                                            and then Has_Defaulted_Discriminants (APT)
                                          then
                                             Slot_Cnt := Slot_Cnt + 1;
                                          end if;
                                       end;
                                    end loop;
                                 end;
                              end loop;
                              Scan_Stmts (SR.L2);
                              Scan_Handlers (SR.L3);
                           when A_Selective_Accept_Statement
                              | A_Timed_Entry_Call_Statement
                              | A_Conditional_Entry_Call_Statement
                              | An_Asynchronous_Select_Statement =>
                              for P in 1 .. List_Length (SR.L1) loop
                                 declare
                                    PR : constant Node_Rec := Get_Node (List_Item (SR.L1, P));
                                 begin
                                    Scan_Stmts (PR.L1);
                                    Scan_Stmts (PR.L2);
                                 end;
                              end loop;
                           when others =>
                              null;
                        end case;
                     end if;
                  end;
               end loop;
            end Scan_Stmts;

            procedure Scan_Decl (D : Node_Id) is
               DR : Node_Rec;
            begin
               if not Node_Valid (D) then
                  return;
               end if;
               DR := Get_Node (D);
               if DR.Elem_Kind /= A_Declaration then
                  return;
               end if;
               case DR.Decl_Kind is
                  when A_Variable_Declaration | A_Constant_Declaration | An_Object_Renaming_Declaration =>
                     if (DR.Decl_Kind = A_Variable_Declaration or else DR.Decl_Kind = A_Constant_Declaration)
                       and then Node_Valid (DR.C1)
                       and then Get_Node (DR.C1).Elem_Kind = A_Definition
                       and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (DR.C1).C2)
                       and then (Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = A_Simple_Expression_Range or else Get_Node (Get_Node (DR.C1).C2).Constraint_Kind = A_Range_Attribute_Reference)
                     then
                        Add_Slot (DR.C1);
                     end if;
                     if List_Length (DR.L1) > 0 then
                        for J in 1 .. List_Length (DR.L1) loop
                           if List_Length (DR.L1) = 1 then
                              Add_Slot (List_Item (DR.L1, J), D);
                           else
                              Add_Slot (List_Item (DR.L1, J), Nil_Node_Id);
                           end if;
                        end loop;
                     else
                        Add_Slot (First_Def_Name (D), D);
                     end if;
                  when A_Subtype_Declaration =>
                     Add_Slot (First_Def_Name (D), D);
                  when A_Single_Task_Declaration | A_Single_Protected_Declaration =>
                     Add_Slot (First_Def_Name (D), D);
                  when A_Package_Declaration =>
                     Scan_List (DR.L2);
                     Scan_List (DR.L3);
                  when A_Package_Body_Declaration =>
                     if not (Node_Valid (DR.Sem_Decl)
                             and then Get_Node (DR.Sem_Decl).Decl_Kind = A_Generic_Package_Declaration)
                     then
                        Scan_List (DR.L2);
                     end if;
                  when A_Package_Body_Stub =>
                     if Ctx.Sem /= null and then Node_Node_Maps.Contains (Ctx.Sem.Subunit_Map, D) then
                        Scan_Decl (Node_Node_Maps.Element (Ctx.Sem.Subunit_Map, D));
                     end if;
                  when A_Package_Instantiation
                     | A_Procedure_Instantiation
                     | A_Function_Instantiation
                  =>
                     if Ctx.Sem /= null and then Has_Sem (D) then
                        declare
                           FObjs : constant Node_Vecs.Vector := Get_Sem (Ctx.Sem, D).Formal_Obj_Decls;
                        begin
                           for FI in 1 .. Natural (Node_Vecs.Length (FObjs)) loop
                              Scan_Decl (Node_Vecs.Element (FObjs, FI));
                           end loop;
                        end;
                     end if;
                     Scan_Decl (DR.Sem_Decl);
                     Scan_Decl (DR.Sem_Body);
                  when others =>
                     null;
               end case;
            end Scan_Decl;
         begin
            Add_Slot (First_Def_Name (Spec), Spec);
            if Has_Known_Discriminants (Spec) then
               declare
                  Discs : constant List_Slice := Get_Node (Get_Node (Spec).C1).L1;
               begin
                  for I in 1 .. List_Length (Discs) loop
                     declare
                        DS : constant Node_Id := List_Item (Discs, I);
                     begin
                        for J in 1 .. List_Length (Get_Node (DS).L1) loop
                           Add_Slot (List_Item (Get_Node (DS).L1, J));
                        end loop;
                     end;
                  end loop;
               end;
            end if;
            Scan_List (BRec.L2);
            Scan_Stmts (BRec.L3);
            Scan_Handlers (BRec.L4);

            declare
               FTy_Name : constant String := "@Frame_" & Sanitize_Ident (To_String (TInfo.Body_Fn));
               FTy_Def  : Unbounded_String := To_Unbounded_String ("type " & FTy_Name & " = { ptr");
               Frm      : constant String := Next_Reg (Ctx.E, "tframe");
               S0       : constant String := Next_Reg (Ctx.E, "tfsl");
               TSI      : Subp_Info := Subp_Maps.Element (Ctx.Subps, Body_Node);
            begin
               for K in 1 .. Slot_Cnt loop
                  Append (FTy_Def, ", ptr");
               end loop;
               Append (FTy_Def, " }");
               Add_Type_Decl (Ctx.E, To_String (FTy_Def));

               TSI.Has_Frame  := True;
               TSI.Frame_Type := To_Unbounded_String (FTy_Name);
               Subp_Maps.Include (Ctx.Subps, Body_Node, TSI);

               Emit_Entry_Alloca (Ctx.E, Frm & " = alloca " & FTy_Name & ", align 8");
               Emit_Inst (Ctx.E, "memset " & Frm & ", 0, " & Img ((Slot_Cnt + 1) * 8) & ", align 8");
               Emit_Inst (Ctx.E, S0 & " = field_ptr " & FTy_Name & ", " & Frm & ", 0");
               Emit_Inst (Ctx.E, "store.ptr %__env, " & S0 & ", align 8");
               Ctx.Cur_Frame_Reg  := To_Unbounded_String (Frm);
               Ctx.Cur_Frame_Type := To_Unbounded_String (FTy_Name);
            end;
         end;
      end if;

      -- Bind current task instance (RM 8.6(17), 9.1): `T'Callable` / `T'Terminated` inside `task body T`
      declare
         Self_Loc : constant String := Next_Reg (Ctx.E, "tself");
         Self_VI  : Var_Info;
      begin
         Emit_Entry_Alloca (Ctx.E, Self_Loc & " = alloca ptr, align 8");
         Emit_Inst (Ctx.E, "store.ptr %__self, " & Self_Loc & ", align 8");
         Self_VI.Kind       := VK_Local_Alloca;
         Self_VI.Pir_Name   := To_Unbounded_String (Self_Loc);
         Self_VI.Pir_Type   := To_Unbounded_String ("ptr");
         Self_VI.Ada_Type   := Spec;
         Self_VI.Align      := 8;
         Self_VI.Owner_Subp := Body_Node;
         Store_In_Capture_Frame (Ctx, First_Def_Name (Spec), Spec, Self_VI);

         Bind_Self_Key (Spec, Self_VI);
         Bind_Self_Key (First_Def_Name (Spec), Self_VI);
         if Node_Valid (Orig_Spec) and then Orig_Spec /= Spec then
            Bind_Self_Key (Orig_Spec, Self_VI);
            Bind_Self_Key (First_Def_Name (Orig_Spec), Self_VI);
         end if;
         Bind_Self_Key (Body_Node, Self_VI);
         Bind_Self_Key (First_Def_Name (Body_Node), Self_VI);

         -- If Spec completes a limited private type in an enclosing package, bind the private view too!
         declare
            Par_P : constant Node_Id := Get_Node (Spec).Parent;
         begin
            if Node_Valid (Par_P) and then Get_Node (Par_P).Elem_Kind = A_Declaration
              and then Get_Node (Par_P).Decl_Kind = A_Package_Declaration
            then
               declare
                  PL2 : constant List_Slice := Get_Node (Par_P).L2;
               begin
                  for I in 1 .. List_Length (PL2) loop
                     declare
                        PD : constant Node_Id := List_Item (PL2, I);
                     begin
                        if Get_Node (PD).Elem_Kind = A_Declaration
                          and then (Get_Node (PD).Decl_Kind = A_Private_Type_Declaration or else Get_Node (PD).Decl_Kind = An_Incomplete_Type_Declaration)
                          and then Full_Type_Decl (PD) = Spec
                        then
                           Bind_Self_Key (PD, Self_VI);
                           Bind_Self_Key (First_Def_Name (PD), Self_VI);
                        end if;
                     end;
                  end loop;
               end;
            end if;
         end;
      end;

      -- Bind task discriminants from @__ada_task_disc (%__self) (RM 9.1)
      if Has_Known_Discriminants (Spec) then
         declare
            DSlots : Disc_Slot_Vecs.Vector;
            DSize  : Natural;
            Disc_P : Unbounded_String;
         begin
            Collect_Disc_Slots (Ctx, Spec, Use_Fields => False, Slots => DSlots, Tot_Size => DSize);
            Emit_Call_Or_Invoke (Ctx, "@__ada_task_disc", "%__self", "ptr", Disc_P, Nounwind => True);
            Bind_Disc_Slots (Ctx, To_String (Disc_P), DSlots);
         end;
      end if;

      L_Unw  := To_Unbounded_String (Next_Label (Ctx.E, "task_unh"));
      L_Done := To_Unbounded_String (Next_Label (Ctx.E, "task_done"));

      -- Top-level handler: unhandled exception silently terminates task (RM 11.4 / 9.2)
      Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => L_Unw,
          Current_Exn   => Null_Unbounded_String,
          In_Handler    => False,
          Cleanup_Depth => 0));

      -- Setup task body finalization list, secondary stack & master (RM 7.6.1(11), 9.3):
      -- Push CK_Fin_List and CK_SS_Mark BEFORE CK_Master so LIFO unwind waits for all
      -- dependent tasks in @__ada_master_leave BEFORE finalizing local objects!
      declare
         Mst_Reg : Unbounded_String;
         Fin_Reg : Unbounded_String;
         SS_Reg  : Unbounded_String;
      begin
         Emit_Call_Or_Invoke (Ctx, "@__ada_fin_enter", "", "ptr", Fin_Reg, Nounwind => True);
         Ctx.Cur_Fin_Reg := Fin_Reg;
         Push_Cleanup (Ctx, CK_Fin_List, To_String (Fin_Reg));

         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "ptr", SS_Reg, Nounwind => True);
         Push_Cleanup (Ctx, CK_SS_Mark, To_String (SS_Reg));

         Emit_Call_Or_Invoke (Ctx, "@__ada_master_enter", "", "ptr", Mst_Reg, Nounwind => True);
         Ctx.Cur_Master_Reg := Mst_Reg;
         Push_Cleanup (Ctx, CK_Master, To_String (Mst_Reg));

         -- Elaborate task declarative part (L2)
         A95_CG_Stmt.Decls.Emit_Decl_List (Ctx, BRec.L2, Is_Global => False, Export_All => False);

         -- Notify activator that activation succeeded (RM 9.2(2))!
         Emit_Call_Or_Invoke (Ctx, "@__ada_task_activated", "%__self", Nounwind => True);

         -- Execute task body statements (L3) + exception handlers (L4),
         -- activating any tasks declared in L2 first (RM 9.2(2)-(5))!
         if List_Length (BRec.L4) > 0 then
            declare
               THdl : constant String := Next_Label (Ctx.E, "task_hdl");
            begin
               Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (THdl),
                   Current_Exn   => Null_Unbounded_String,
                   In_Handler    => False,
                   Cleanup_Depth => Cleanup_Depth (Ctx)));
               if not Is_Terminated (Ctx.E) then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate", To_String (Mst_Reg));
               end if;
               Emit_Stmt_List (Ctx, BRec.L3);
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & To_String (L_Done));
               end if;
               Handler_Vecs.Delete_Last (Ctx.Handlers);
               Emit_Exception_Handlers (Ctx, BRec.L4, THdl, To_String (L_Done));
            end;
         else
            if not Is_Terminated (Ctx.E) then
               Emit_Call_Or_Invoke (Ctx, "@__ada_master_activate", To_String (Mst_Reg));
            end if;
            Emit_Stmt_List (Ctx, BRec.L3);
            if not Is_Terminated (Ctx.E) then
               Emit_Term (Ctx.E, "jmp " & To_String (L_Done));
            end if;
         end if;
      end;

      Handler_Vecs.Delete_Last (Ctx.Handlers);

      -- Unhandled exception in task -> mark body completed BEFORE waiting for dependents (RM 9.3(5))
      Emit_Label (Ctx.E, To_String (L_Unw), "%texn: ptr");
      Emit_Call_Or_Invoke (Ctx, "@__ada_task_body_completed", "%__self", Nounwind => True);
      Emit_Unwind_To (Ctx, 0);
      Emit_Call_Or_Invoke (Ctx, "@__ada_task_completed", "%__self", Nounwind => True);
      Emit_Term (Ctx.E, "ret");

      -- Normal completion -> mark body completed BEFORE waiting for dependents (RM 9.3(5))
      Emit_Label (Ctx.E, To_String (L_Done));
      Emit_Call_Or_Invoke (Ctx, "@__ada_task_body_completed", "%__self", Nounwind => True);
      Emit_Unwind_To (Ctx, 0);
      Emit_Call_Or_Invoke (Ctx, "@__ada_task_completed", "%__self", Nounwind => True);
      Emit_Term (Ctx.E, "ret");

      End_Func (Ctx.E, Saved);
      Restore_Subp_State (Ctx, Snap);
      Ctx.Label_Cleanups := Saved_Labels;
      Ctx.Dyn_Sub_Lo := Saved_Dyn_Lo;
      Ctx.Dyn_Sub_Hi := Saved_Dyn_Hi;
      for AK_Idx in 1 .. Natural (Node_Vecs.Length (Added_Self_Ks)) loop
         declare
            K : constant Node_Id := Node_Vecs.Element (Added_Self_Ks, AK_Idx);
         begin
            if Var_Maps.Contains (Ctx.Vars, K) then
               Var_Maps.Delete (Ctx.Vars, K);
            end if;
         end;
      end loop;
      declare
         C : Var_Maps.Cursor := Var_Maps.First (Saved_Self_Vs);
      begin
         while Var_Maps.Has_Element (C) loop
         Var_Maps.Include (Ctx.Vars, Var_Maps.Key (C), Var_Maps.Element (C));
                  Var_Maps.Next (C);
         end loop;
      end;
      declare
         C : Node_Str_Maps.Cursor := Node_Str_Maps.First (Saved_Cons);
      begin
         while Node_Str_Maps.Has_Element (C) loop
         declare
            K : constant Node_Id := Node_Str_Maps.Key (C);
         begin
            if Var_Maps.Contains (Ctx.Vars, K) then
               declare
                  VI : Var_Info := Var_Maps.Element (Ctx.Vars, K);
               begin
                  VI.Constrained_Reg := Node_Str_Maps.Element (C);
                  Var_Maps.Include (Ctx.Vars, K, VI);
               end;
            end if;
         end;
                  Node_Str_Maps.Next (C);
         end loop;
      end;

      -- Mark local task type elaborated for ABE guard (RM 3.11(14), 9.2(4))
      if Node_Valid (Spec) and then Node_Str_Maps.Contains (Task_Elab_Flags, Spec)
        and then not Is_Terminated (Ctx.E)
      then
         if Node_Str_Maps.Contains (Task_Local_Elab_Flags, Spec)
           and then Task_CG_Maps.Contains (Ctx.Tasks, Spec)
           and then Task_CG_Maps.Element (Ctx.Tasks, Spec).Parent_Subp = Ctx.Cur_Subp_Node
         then
            Emit_Inst
              (Ctx.E,
               "store.i8 1, " & To_String (Node_Str_Maps.Element (Task_Local_Elab_Flags, Spec)) & ", align 1");
         end if;
         declare
            FA : constant String := Next_Reg (Ctx.E, "tefe");
         begin
            Emit_Inst (Ctx.E, FA & " = addr " & To_String (Node_Str_Maps.Element (Task_Elab_Flags, Spec)));
            Emit_Inst (Ctx.E, "store.i8 1, " & FA & ", align 1");
         end;
      end if;
   end Emit_Task_Body;

   function Emit_Create_Task
     (Ctx          : A95_CG_State.Context;
      Task_Type    : Node_Id;
      Activate_Now : Boolean := False) return String
   is
      TDecl   : constant Node_Id := Resolve_Task_Decl (Task_Type);
      TInfo   : Task_CG_Info;
      Fn_Ptr  : constant String := Next_Reg (Ctx.E, "tfn");
      M_Reg   : Unbounded_String := Ctx.Cur_Master_Reg;
      Env_Reg : Unbounded_String := To_Unbounded_String ("null");
      TH_Reg  : Unbounded_String;
   begin
      if not Node_Valid (TDecl) then
         return "null";
      end if;
      Ensure_Master_Runs_First_On_Unwind (Ctx);
      if not Task_CG_Maps.Contains (Ctx.Tasks, TDecl) then
         Register_Task_Spec (Ctx, TDecl, Nil_Node_Id);
      end if;
      if not Task_CG_Maps.Contains (Ctx.Tasks, TDecl) then
         return "null";
      end if;

      TInfo := Task_CG_Maps.Element (Ctx.Tasks, TDecl);
      -- RM 3.11(14), 9.2(4): Task Access-Before-Elaboration check when activating a task
      -- (immediately via allocator or from an inner scope where the task body cannot follow).
      if Ctx.Enable_Checks and then Node_Str_Maps.Contains (Task_Elab_Flags, TDecl)
        and then (Activate_Now or else TInfo.Parent_Subp /= Ctx.Cur_Subp_Node)
        and then not Is_Terminated (Ctx.E)
      then
         declare
            FV  : constant String := Next_Reg (Ctx.E, "tefv");
            Bad : constant String := Next_Reg (Ctx.E, "tefb");
         begin
            if Node_Str_Maps.Contains (Task_Local_Elab_Flags, TDecl)
              and then TInfo.Parent_Subp = Ctx.Cur_Subp_Node
            then
               Emit_Inst
                 (Ctx.E,
                  FV & " = load.i8 " & To_String (Node_Str_Maps.Element (Task_Local_Elab_Flags, TDecl)) & ", align 1");
            else
               declare
                  FA : constant String := Next_Reg (Ctx.E, "tefa");
               begin
                  Emit_Inst (Ctx.E, FA & " = addr " & To_String (Node_Str_Maps.Element (Task_Elab_Flags, TDecl)));
                  Emit_Inst (Ctx.E, FV & " = load.i8 " & FA & ", align 1");
               end;
            end if;
            Emit_Inst (Ctx.E, Bad & " = cmp_eq.i8 " & FV & ", 0");
            Emit_Check_Fail_If (Ctx, Bad, Program_Error_Tag (Ctx));
         end;
      end if;
      Add_Extern_Func (Ctx.E, To_String (TInfo.Body_Fn),
        "extern func " & To_String (TInfo.Body_Fn) & "(%env: ptr, %self: ptr) -> void cc ""c""");
      Emit_Inst (Ctx.E, Fn_Ptr & " = addr " & To_String (TInfo.Body_Fn));

      if Length (M_Reg) = 0 then
         -- Library-level package task (no local master): attach to environment task master!
         Emit_Call_Or_Invoke (Ctx, "@__ada_master_env", "", "ptr", M_Reg, Nounwind => True);
      end if;

      if TInfo.Needs_SL then
         if Node_Valid (TInfo.Parent_Subp) then
            Env_Reg := To_Unbounded_String (Emit_Static_Link_To (Ctx, TInfo.Parent_Subp));
         elsif Length (Ctx.Cur_Frame_Reg) > 0 then
            Env_Reg := Ctx.Cur_Frame_Reg;
         elsif Length (Ctx.Cur_SL_Reg) > 0 then
            Env_Reg := Ctx.Cur_SL_Reg;
         end if;
      end if;

      declare
         NE_Arg : Unbounded_String := To_Unbounded_String (Img (TInfo.Num_Entries));
      begin
         if Dyn_Task_Maps.Contains (Dyn_Task_Map, TDecl) then
            declare
               NEA : constant String := Next_Reg (Ctx.E, "tnea");
               NEV : constant String := Next_Reg (Ctx.E, "tnev");
            begin
               Emit_Inst (Ctx.E, NEA & " = addr " & To_String (Dyn_Task_Maps.Element (Dyn_Task_Map, TDecl).NE_Sym));
               Emit_Inst (Ctx.E, NEV & " = load.i32 " & NEA & ", align 4");
               NE_Arg := To_Unbounded_String (NEV);
            end;
         end if;

         if Has_Known_Discriminants (TDecl) then
            declare
               DSlots   : Disc_Slot_Vecs.Vector;
               DSize    : Natural;
               Alloc_Sz : Natural;
               Disc_Ptr : Unbounded_String;
            begin
               Collect_Disc_Slots (Ctx, TDecl, Use_Fields => False, Slots => DSlots, Tot_Size => DSize);
               Alloc_Sz := Natural'Max (8, DSize);
               Emit_Call_Or_Invoke (Ctx, "@__ada_alloc", Img (Alloc_Sz), "ptr", Disc_Ptr);
               Emit_Inst (Ctx.E, "memset " & To_String (Disc_Ptr) & ", 0, " & Img (Alloc_Sz) & ", align 8");
               Emit_Store_Disc_Values (Ctx, To_String (Disc_Ptr), Task_Type, DSlots);
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_create_ex",
                 To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_Reg) & ", "
                 & To_String (Disc_Ptr) & ", " & To_String (NE_Arg),
                 "ptr", TH_Reg);
            end;
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_task_create",
              To_String (M_Reg) & ", " & Fn_Ptr & ", " & To_String (Env_Reg) & ", " & To_String (NE_Arg),
              "ptr", TH_Reg);
         end if;
      end;

      if Ctx.Enable_Checks and then Node_Str_Maps.Contains (Task_Elab_Flags, TDecl)
        and then Length (TH_Reg) > 0 and then not Is_Terminated (Ctx.E)
      then
         if Node_Str_Maps.Contains (Task_Local_Elab_Flags, TDecl)
           and then TInfo.Parent_Subp = Ctx.Cur_Subp_Node
         then
            Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_elab_flag",
              To_String (TH_Reg) & ", " & To_String (Node_Str_Maps.Element (Task_Local_Elab_Flags, TDecl)),
              Nounwind => True);
         else
            declare
               FA : constant String := Next_Reg (Ctx.E, "tefp");
            begin
               Emit_Inst (Ctx.E, FA & " = addr " & To_String (Node_Str_Maps.Element (Task_Elab_Flags, TDecl)));
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_set_elab_flag",
                 To_String (TH_Reg) & ", " & FA, Nounwind => True);
            end;
         end if;
      end if;

      if Activate_Now and then Length (TH_Reg) > 0 then
         Emit_Call_Or_Invoke (Ctx, "@__ada_task_activate", To_String (TH_Reg));
      end if;

      return To_String (TH_Reg);
   end Emit_Create_Task;

   -- =========================================================================
   -- Protected Types & Objects: Register, Body, Init
   -- =========================================================================

   procedure Register_Protected_Spec (Ctx : A95_CG_State.Context; Decl : Node_Id) is
      PDecl    : constant Node_Id := Resolve_Prot_Decl (Decl);
      PDef     : Node_Id;
      Info     : Prot_CG_Info;
      Next_Idx : Natural := 0;

      procedure Scan_Prot_Items (Items : List_Slice) is
      begin
         for I in 1 .. List_Length (Items) loop
            declare
               It   : constant Node_Id := List_Item (Items, I);
               IRec : constant Node_Rec := Get_Node (It);
            begin
               if IRec.Elem_Kind = A_Declaration and then IRec.Decl_Kind = An_Entry_Declaration then
                  declare
                     EI    : Entry_CG_Info;
                     Count : Natural := 1;
                     DN    : constant Node_Id := First_Def_Name (It);
                  begin
                     EI.Owner_Node   := PDecl;
                     EI.Is_Protected := True;
                     EI.Base_Idx     := Next_Idx;
                     if Node_Valid (IRec.C1) then
                        EI.Is_Family := True;
                        Get_Entry_Family_Bounds (Ctx, IRec.C1, EI.Fam_Lo, EI.Fam_Hi);
                        if EI.Fam_Hi >= EI.Fam_Lo then
                           Count := Natural (EI.Fam_Hi - EI.Fam_Lo + 1);
                        end if;
                     end if;
                     Build_Entry_Packet_Type (Ctx, It, EI.Pkt_Type, EI.Has_Params);
                     EI.Barrier_Fn := To_Unbounded_String (Mangle_Name (Ctx, It, "ada_pb"));
                     EI.Body_Fn    := To_Unbounded_String (Mangle_Name (Ctx, It, "ada_pe"));
                     Entry_CG_Maps.Include (Ctx.Entries, It, EI);
                     if Node_Valid (DN) then
                        Entry_CG_Maps.Include (Ctx.Entries, DN, EI);
                     end if;
                     Next_Idx := Next_Idx + Count;
                  end;
               elsif IRec.Elem_Kind = A_Declaration
                 and then (IRec.Decl_Kind = A_Procedure_Declaration
                           or else IRec.Decl_Kind = A_Function_Declaration)
               then
                  declare
                     Unused : Subp_Info;
                     pragma Warnings (Off, Unused);
                  begin
                     Unused := Resolve_Or_Register_Subp (Ctx, It);
                  end;
               elsif IRec.Elem_Kind = A_Pragma
                 and then (IRec.Pragma_Kind = A_Priority_Pragma
                           or else IRec.Pragma_Kind = An_Interrupt_Priority_Pragma)
                 and then List_Length (IRec.L1) >= 1
               then
                  declare
                     Arg : constant Node_Id := Get_Node (List_Item (IRec.L1, 1)).C2;
                  begin
                     Info.Ceiling_Prio := Integer (Static_I64 (Ctx, Arg, 0));
                  end;
               end if;
            end;
         end loop;
      end Scan_Prot_Items;
      -- RM 9.4(11), 3.8(18): Elaborate non-discriminant-dependent subtype constraints
      -- of private component declarations at protected type/object elaboration time.
      procedure Elaborate_Prot_Comp_Constraints is
         Disc_Defs : Node_Vecs.Vector;

         function Mentions_Prot_Disc (N : Node_Id) return Boolean is
         begin
            if not Node_Valid (N) or else Node_Vecs.Is_Empty (Disc_Defs) then
               return False;
            end if;
            declare
               R : constant Node_Rec := Get_Node (N);
            begin
               if Node_Valid (R.Sem_Def) then
                  for DD_Idx in 1 .. Natural (Node_Vecs.Length (Disc_Defs)) loop
                     if R.Sem_Def = Node_Vecs.Element (Disc_Defs, DD_Idx) then
                        return True;
                     end if;
                  end loop;
               end if;
               if Mentions_Prot_Disc (R.C1) or else Mentions_Prot_Disc (R.C2)
                 or else Mentions_Prot_Disc (R.C3) or else Mentions_Prot_Disc (R.C4)
               then
                  return True;
               end if;
               for K in 1 .. List_Length (R.L1) loop
                  if Mentions_Prot_Disc (List_Item (R.L1, K)) then
                     return True;
                  end if;
               end loop;
               for K in 1 .. List_Length (R.L2) loop
                  if Mentions_Prot_Disc (List_Item (R.L2, K)) then
                     return True;
                  end if;
               end loop;
            end;
            return False;
         end Mentions_Prot_Disc;
      begin
         if not Node_Valid (PDef) or else Is_Terminated (Ctx.E) then
            return;
         end if;
         if Has_Known_Discriminants (PDecl) then
            declare
               DL : constant List_Slice := Get_Node (Get_Node (PDecl).C1).L1;
            begin
               for I in 1 .. List_Length (DL) loop
                  declare
                     DS : constant Node_Id := List_Item (DL, I);
                  begin
                     for J in 1 .. List_Length (Get_Node (DS).L1) loop
                        Node_Vecs.Append (Disc_Defs, List_Item (Get_Node (DS).L1, J));
                     end loop;
                  end;
               end loop;
            end;
         end if;
         declare
            Priv_Items : constant List_Slice := Get_Node (PDef).L2;
         begin
            for I in 1 .. List_Length (Priv_Items) loop
               declare
                  It   : constant Node_Id  := List_Item (Priv_Items, I);
                  IRec : constant Node_Rec := Get_Node (It);
               begin
                  if IRec.Elem_Kind = A_Declaration
                    and then IRec.Decl_Kind = A_Component_Declaration
                    and then Node_Valid (IRec.C1)
                  then
                     declare
                        Sub : Node_Id := IRec.C1;
                     begin
                        if Get_Node (Sub).Def_Kind = A_Component_Definition
                          and then Node_Valid (Get_Node (Sub).C1)
                        then
                           Sub := Get_Node (Sub).C1;
                        end if;
                        if Node_Valid (Sub)
                          and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (Sub).C2)
                        then
                           declare
                              Con : constant Node_Id  := Get_Node (Sub).C2;
                              CR  : constant Node_Rec := Get_Node (Con);
                           begin
                              if CR.Constraint_Kind = A_Discriminant_Constraint
                                and then not Mentions_Prot_Disc (Con)
                              then
                                 for AI in 1 .. List_Length (CR.L1) loop
                                    declare
                                       A      : constant Node_Id := List_Item (CR.L1, AI);
                                       Expr_N : Node_Id := A;
                                    begin
                                       if Get_Node (A).Elem_Kind = An_Association then
                                          Expr_N := Get_Node (A).C2;
                                       end if;
                                       if Node_Valid (Expr_N) and then not Is_Terminated (Ctx.E) then
                                          declare
                                             Unused_EV : constant Expr_Val := Emit_Expr (Ctx, Expr_N);
                                             pragma Unreferenced (Unused_EV);
                                          begin
                                             null;
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              elsif CR.Constraint_Kind = An_Index_Constraint
                                and then not Mentions_Prot_Disc (Con)
                              then
                                 for AI in 1 .. List_Length (CR.L1) loop
                                    if not Is_Terminated (Ctx.E) then
                                       declare
                                          RTy, Lo_R, Hi_R : Unbounded_String;
                                          pragma Warnings (Off, RTy);
                                          pragma Warnings (Off, Lo_R);
                                          pragma Warnings (Off, Hi_R);
                                       begin
                                          Emit_Discrete_Range (Ctx, List_Item (CR.L1, AI), RTy, Lo_R, Hi_R);
                                       end;
                                    end if;
                                 end loop;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end Elaborate_Prot_Comp_Constraints;
   begin
      if not Node_Valid (PDecl) then
         return;
      end if;
      PDef := Prot_Def_Of (PDecl);
      if Prot_CG_Maps.Contains (Ctx.Prots, PDecl) then
         if not Is_Terminated (Ctx.E)
           and then not A95_CG_State.Node_Sets.Contains (Prot_Elab_Done, PDecl)
           and then Get_Node (PDecl).Unit = Ctx.Cur_Unit
           and then (Get_Node (PDecl).Decl_Kind = A_Protected_Type_Declaration or else Get_Node (PDecl).Decl_Kind = A_Single_Protected_Declaration)
         then
            A95_CG_State.Node_Sets.Insert (Prot_Elab_Done, PDecl);
            Elaborate_Prot_Comp_Constraints;
         end if;
         return;
      end if;

      if Node_Valid (PDef) then
         Scan_Prot_Items (Get_Node (PDef).L1);
         Scan_Prot_Items (Get_Node (PDef).L2);
      end if;

      Info.Num_Entries := Next_Idx;
      Info.Barrier_Tbl := To_Unbounded_String (Mangle_Name (Ctx, PDecl, "ada_pbtbl"));
      Info.Body_Tbl    := To_Unbounded_String (Mangle_Name (Ctx, PDecl, "ada_petbl"));
      declare
         TI : constant Type_Info := Get_Type_Info (Ctx, PDecl);
      begin
         Info.Data_Size := Natural'Max (16, TI.Byte_Size);
      end;

      Prot_CG_Maps.Include (Ctx.Prots, PDecl, Info);
      declare
         DN : constant Node_Id := First_Def_Name (PDecl);
      begin
         if Node_Valid (DN) then
            Prot_CG_Maps.Include (Ctx.Prots, DN, Info);
         end if;
      end;
      if not Is_Terminated (Ctx.E)
        and then not A95_CG_State.Node_Sets.Contains (Prot_Elab_Done, PDecl)
        and then Get_Node (PDecl).Unit = Ctx.Cur_Unit
        and then (Get_Node (PDecl).Decl_Kind = A_Protected_Type_Declaration or else Get_Node (PDecl).Decl_Kind = A_Single_Protected_Declaration)
      then
         A95_CG_State.Node_Sets.Insert (Prot_Elab_Done, PDecl);
         Elaborate_Prot_Comp_Constraints;
      end if;
   end Register_Protected_Spec;

   procedure Emit_Protected_Body (Ctx : A95_CG_State.Context; Body_Node : Node_Id) is
      BRec    : constant Node_Rec := Get_Node (Body_Node);
      Spec    : Node_Id := BRec.Sem_Decl;
      PInfo   : Prot_CG_Info;
      Op_List : constant List_Slice := BRec.L2;

      type Slot_Pair is record
         Barrier_Sym : Unbounded_String;
         Body_Sym    : Unbounded_String;
      end record;
      package Slot_Vecs is new A95_Containers.Vectors (Natural, Slot_Pair);
      Slots : Slot_Vecs.Vector;

      type Saved_Op_Entry is record
         Spec_Key : Node_Id := Nil_Node_Id;
         Body_Key : Node_Id := Nil_Node_Id;
         Def_Key  : Node_Id := Nil_Node_Id;
         Pub_Info : Subp_Info;
         Int_Sym  : Unbounded_String;
      end record;
      package Saved_Op_Vecs is new A95_Containers.Vectors (Natural, Saved_Op_Entry);
      Saved_Ops : Saved_Op_Vecs.Vector;

      procedure Emit_Prot_Subprogram
        (Subp_Body : Node_Id;
         Is_Func   : Boolean;
         Pub_Sym   : String;
         Int_Sym   : String)
      is
         SRec         : constant Node_Rec := Get_Node (Subp_Body);
         SI           : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Subp_Body);
         Snap         : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
         Saved_Labels : constant Node_Int_Maps.Map := Ctx.Label_Cleanups;
         Saved        : Func_Buffer;
         Saved_W      : Func_Buffer;
         Params       : Unbounded_String;
         Ret_Pir      : Unbounded_String;
         PNames       : Asis.Store.Str_Vecs.Vector;
         Fwd_Args     : Unbounded_String;
         Unlock_Fn    : constant String := A95_Containers.Sel_Str (Is_Func, "@__ada_prot_unlock", "@__ada_prot_unlock_service");
      begin
         Reset_Subp_State (Ctx);
         Node_Int_Maps.Clear (Ctx.Label_Cleanups);

         -- Protected operations take %__prot: ptr as first param (NEVER overwritten as Cur_SL_Reg!)
         Params := To_Unbounded_String
           (Build_Param_Sig (Ctx, Subp_Body, True, SI.Ret_Composite, SI.Ret_Type, With_Names => True));

         if not Is_Func or else SI.Ret_Composite then
            Ret_Pir := To_Unbounded_String ("void");
         elsif SI.Ret_Uncon_Arr or else SI.Ret_ClassWide or else SI.Ret_By_Ref then
            Ret_Pir := To_Unbounded_String ("ptr");
         else
            Ret_Pir := Get_Type_Info (Ctx, SI.Ret_Type).Pir_Type;
            if Length (Ret_Pir) = 0 then
               Ret_Pir := To_Unbounded_String ("i64");
            end if;
         end if;

         -- Parse formal parameter names from Params signature
         declare
            Pos  : Positive := 1;
            PStr : constant String := To_String (Params);
         begin
            while Pos <= PStr'Last loop
               declare
                  Pct : constant Natural := Ada.Strings.Fixed.Index (PStr (Pos .. PStr'Last), "%");
                  Col : Natural;
               begin
                  exit when Pct = 0;
                  Col := Ada.Strings.Fixed.Index (PStr (Pct .. PStr'Last), ":");
                  exit when Col = 0;
                  Asis.Store.Str_Vecs.Append (PNames, To_Unbounded_String (Ada.Strings.Fixed.Trim (PStr (Pct .. Col - 1), Ada.Strings.Both)));
                  Pos := Col + 1;
               end;
            end loop;
         end;

         for K in 1 .. Natural (Asis.Store.Str_Vecs.Length (PNames)) loop
            if K > 1 then
               Append (Fwd_Args, ", ");
            end if;
            Append (Fwd_Args, Asis.Store.Str_Vecs.Element (PNames, K));
         end loop;

         -- -------------------------------------------------------------------
         -- 1. Internal non-locking body: Int_Sym (called by wrapper & sibling ops/barriers/entries)
         -- -------------------------------------------------------------------
         if Length (Params) > 0 and then Ada.Strings.Unbounded.Element (Params, 1) = '(' then
            Begin_Func (Ctx.E, Saved, "func " & Int_Sym & To_String (Params));
         else
            Begin_Func (Ctx.E, Saved,
              "func " & Int_Sym & "(" & To_String (Params) & ") -> " & To_String (Ret_Pir) & " cc ""c""");
         end if;

         Ctx.Cur_Subp_Node  := Subp_Body;
         Ctx.Cur_Is_Func    := Is_Func;
         Ctx.Cur_Ret_Type   := SI.Ret_Type;
         Ctx.Cur_Ret_Comp   := SI.Ret_Composite;
         Ctx.Cur_Ret_Uncon  := SI.Ret_Uncon_Arr;
         Ctx.Cur_Ret_By_Ref := SI.Ret_By_Ref;
         Ctx.Cur_Prot_Reg   := To_Unbounded_String ("%__prot");
         if SI.Ret_Composite then
            Ctx.Cur_Ret_Ptr := To_Unbounded_String ("%__ret");
         end if;

         declare
            PIdx : Natural := 0;
         begin
            if Natural (Asis.Store.Str_Vecs.Length (PNames)) >= 1 then
               Ctx.Cur_Prot_Reg := Asis.Store.Str_Vecs.Element (PNames, 1);
               PIdx := 1;
            end if;
            if SI.Ret_Composite and then Natural (Asis.Store.Str_Vecs.Length (PNames)) > PIdx then
               PIdx := PIdx + 1;
               Ctx.Cur_Ret_Ptr := Asis.Store.Str_Vecs.Element (PNames, PIdx);
            end if;

            -- Load enclosing subprogram static link from hidden slot at %__prot + 8 (Ch9 C9)
            Load_Prot_Enclosing_SL (Ctx, To_String (Ctx.Cur_Prot_Reg));

            -- Bind protected discriminants & private components using %__prot
            Bind_Protected_Components (Ctx, Spec, To_String (Ctx.Cur_Prot_Reg));

            for I in 1 .. List_Length (SRec.L2) loop
               declare
                  PS   : constant Node_Id := List_Item (SRec.L2, I);
                  PRec : constant Node_Rec := Get_Node (PS);
                  Mode : constant Mode_Kinds := PRec.Mode_Kind;
                  Is_A : constant Boolean := PRec.Trait_Kind = An_Access_Definition_Trait;
               begin
                  for J in 1 .. List_Length (PRec.L1) loop
                     PIdx := PIdx + 1;
                     declare
                        DN          : constant Node_Id := List_Item (PRec.L1, J);
                        PT          : constant Node_Id := Param_Ada_Type (PS, DN);
                        TI          : constant Type_Info := Get_Type_Info (Ctx, PT);
                        Is_Mut_Disc : constant Boolean :=
                          not Is_A and then Is_Out_Or_InOut (Mode)
                          and then TI.Kind = TK_Record
                          and then Has_Defaulted_Discriminants (PT);
                        PName_U     : Unbounded_String;
                        VI          : Var_Info;
                     begin
                        if PIdx <= Natural (Asis.Store.Str_Vecs.Length (PNames)) then
                           PName_U := Asis.Store.Str_Vecs.Element (PNames, PIdx);
                        else
                           PName_U := To_Unbounded_String ("%p" & Img (PIdx));
                        end if;
                        declare
                           PName : constant String := To_String (PName_U);
                        begin
                           VI.Ada_Type   := PT;
                           VI.Owner_Subp := Subp_Body;
                           VI.Align      := Natural'Max (1, TI.Align);
                           if Is_A then
                              declare
                                 Loc : constant String := Next_Reg (Ctx.E, "ppacc");
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Loc & " = alloca ptr, align 8");
                                 Emit_Inst (Ctx.E, "store.ptr " & PName & ", " & Loc & ", align 8");
                                 VI.Kind     := VK_Local_Alloca;
                                 VI.Pir_Name := To_Unbounded_String (Loc);
                                 VI.Pir_Type := To_Unbounded_String ("ptr");
                                 VI.Align    := 8;
                              end;
                              if PIdx < Natural (Asis.Store.Str_Vecs.Length (PNames)) then
                                 PIdx := PIdx + 1;
                                 VI.Acc_Level_Reg := Asis.Store.Str_Vecs.Element (PNames, PIdx);
                              end if;
                           elsif TI.Kind = TK_Unconstrained_Array then
                              declare
                                 Unp : Expr_Val;
                              begin
                                 A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, PName, PT, Unp);
                                 VI.Kind        := VK_Uncon_Array_Param;
                                 VI.Pir_Name    := Unp.Reg;
                                 VI.Pir_Type    := To_Unbounded_String ("ptr");
                                 VI.NDims       := Unp.NDims;
                                 VI.First_Regs  := Unp.First_Regs;
                                 VI.Last_Regs   := Unp.Last_Regs;
                                 VI.Has_Desc    := True;
                                 VI.Desc_Global := To_Unbounded_String (PName);
                              end;
                           elsif TI.Kind /= TK_Scalar or else Is_Out_Or_InOut (Mode) then
                              VI.Kind     := VK_Param_Ptr;
                              VI.Pir_Name := To_Unbounded_String (PName);
                              if TI.Kind = TK_Scalar then
                                 VI.Pir_Type := TI.Pir_Type;
                              else
                                 VI.Pir_Type := To_Unbounded_String ("ptr");
                              end if;
                              if Is_Mut_Disc and then PIdx < Natural (Asis.Store.Str_Vecs.Length (PNames)) then
                                 PIdx := PIdx + 1;
                                 VI.Constrained_Reg := Asis.Store.Str_Vecs.Element (PNames, PIdx);
                              elsif not Is_Unconstrained (PT)
                                or else (TI.Kind = TK_Record
                                         and then Has_Known_Discriminants (Full_Type_Decl (Base_Type_Decl (PT))))
                              then
                                 VI.Is_Constrained := True;
                              end if;
                           else
                              declare
                                 Loc : constant String := Next_Reg (Ctx.E, "pp");
                                 PTy : constant String := To_String (TI.Pir_Type);
                              begin
                                 Emit_Entry_Alloca (Ctx.E, Loc & " = alloca " & PTy & ", align " & Img (VI.Align));
                                 Emit_Inst (Ctx.E, "store." & PTy & " " & PName & ", " & Loc & ", align " & Img (VI.Align));
                                 VI.Kind     := VK_Local_Alloca;
                                 VI.Pir_Name := To_Unbounded_String (Loc);
                                 VI.Pir_Type := TI.Pir_Type;
                              end;
                           end if;
                           Var_Maps.Include (Ctx.Vars, DN, VI);
                        end;
                     end;
                  end loop;
               end;
            end loop;
         end;

         Emit_Block_Body (Ctx, SRec.L3, SRec.L4, SRec.L5, Is_Subp => True);
         if not Is_Terminated (Ctx.E) then
            Emit_Copy_Outs (Ctx);
            Emit_Unwind_To (Ctx, 0);
            if Is_Func then
               Emit_Raise_Tag (Ctx, Program_Error_Tag (Ctx));
            else
               Emit_Term (Ctx.E, "ret");
            end if;
         end if;
         End_Func (Ctx.E, Saved);

         -- -------------------------------------------------------------------
         -- 2. Public locking wrapper: Pub_Sym (locks, calls Int_Sym, unlocks via read/write lock)
         -- -------------------------------------------------------------------
         Reset_Subp_State (Ctx);
         if Length (Params) > 0 and then Ada.Strings.Unbounded.Element (Params, 1) = '(' then
            Begin_Func (Ctx.E, Saved_W, "export func " & Pub_Sym & To_String (Params));
         else
            Begin_Func (Ctx.E, Saved_W,
              "export func " & Pub_Sym & "(" & To_String (Params) & ") -> " & To_String (Ret_Pir) & " cc ""c""");
         end if;

         declare
            Prot_P_U : Unbounded_String := To_Unbounded_String ("%__prot");
            Hdr_R    : constant String := Next_Reg (Ctx.E, "phdr");
            Unw_L    : constant String := Next_Label (Ctx.E, "punw");
            PExn     : constant String := Next_Reg (Ctx.E, "pexn");
            Call_R   : Unbounded_String;
            Lock_K   : Cleanup_Kind := CK_Prot_Lock;
         begin
            if Natural (Asis.Store.Str_Vecs.Length (PNames)) >= 1 then
               Prot_P_U := Asis.Store.Str_Vecs.Element (PNames, 1);
            end if;
            if Is_Func then
               Lock_K := CK_Prot_Read_Lock;
            end if;
            Emit_Inst (Ctx.E, Hdr_R & " = load.ptr " & To_String (Prot_P_U) & ", align 8");
            Emit_Call_Or_Invoke (Ctx, "@__ada_prot_lock", Hdr_R, Nounwind => True);
            Push_Cleanup (Ctx, Lock_K, Hdr_R);

            Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
                Current_Exn   => Null_Unbounded_String,
                In_Handler    => False,
                Cleanup_Depth => Cleanup_Depth (Ctx)));
            Emit_Call_Or_Invoke (Ctx, Int_Sym, To_String (Fwd_Args), To_String (Ret_Pir), Call_R);
            Handler_Vecs.Delete_Last (Ctx.Handlers);
            Pop_Cleanup (Ctx, Lock_K);

            Emit_Call_Or_Invoke (Ctx, Unlock_Fn, Hdr_R, Nounwind => False);
            if To_String (Ret_Pir) = "void" or else Length (Call_R) = 0 then
               Emit_Term (Ctx.E, "ret");
            else
               Emit_Term (Ctx.E, "ret " & To_String (Call_R));
            end if;

            Emit_Label (Ctx.E, Unw_L, PExn & ": ptr");
            Emit_Call_Or_Invoke (Ctx, Unlock_Fn, Hdr_R, Nounwind => True);
            Emit_Raise_Occurrence (Ctx, PExn);
         end;

         End_Func (Ctx.E, Saved_W);
         Restore_Subp_State (Ctx, Snap);
         Ctx.Label_Cleanups := Saved_Labels;
      end Emit_Prot_Subprogram;

      procedure Emit_Prot_Entry_Body (EBody : Node_Id) is
         ERec         : constant Node_Rec := Get_Node (EBody);
         EI           : Entry_CG_Info;
         Found_EI     : Boolean := False;
         Snap         : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
         Saved_Labels : constant Node_Int_Maps.Map := Ctx.Label_Cleanups;
         Saved_B      : Func_Buffer;
         Saved_E      : Func_Buffer;
      begin
         Find_Entry_Info (Ctx, EBody, EI, Found_EI);
         if not Found_EI then
            -- Match entry declaration by name in Spec
            declare
               EName_U : Unbounded_String;
               PDef    : constant Node_Id := Prot_Def_Of (Spec);
            begin
               if Node_Valid (First_Def_Name (EBody)) then
                  EName_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (First_Def_Name (EBody)).Name)));
               end if;
               if Node_Valid (PDef) and then Length (EName_U) > 0 then
                  for Pass in 1 .. 2 loop
                     declare
                        Lst : List_Slice;
                     begin
                        if Pass = 1 then
                           Lst := Get_Node (PDef).L1;
                        else
                           Lst := Get_Node (PDef).L2;
                        end if;
                        for K in 1 .. List_Length (Lst) loop
                           declare
                              It : constant Node_Id := List_Item (Lst, K);
                           begin
                              if Get_Node (It).Decl_Kind = An_Entry_Declaration
                                and then Node_Valid (First_Def_Name (It))
                                and then To_Lower (Name_Text (Get_Node (First_Def_Name (It)).Name)) = To_String (EName_U)
                              then
                                 Find_Entry_Info (Ctx, It, EI, Found_EI);
                                 exit;
                              end if;
                           end;
                        end loop;
                     end;
                     exit when Found_EI;
                  end loop;
               end if;
            end;
         end if;

         if not Found_EI then
            return;
         end if;

         -- 1. Emit barrier function: export func @ada_pb_<name>(%__prot: ptr, %__slot: i32) -> i8 cc "c"
         Reset_Subp_State (Ctx);
         Node_Int_Maps.Clear (Ctx.Label_Cleanups);
         Begin_Func (Ctx.E, Saved_B,
           "export func " & To_String (EI.Barrier_Fn) & "(%__prot: ptr, %__slot: i32) -> i8 cc ""c""");
         Ctx.Cur_Subp_Node := EBody;
         Ctx.Cur_Prot_Reg  := To_Unbounded_String ("%__prot");
         Load_Prot_Enclosing_SL (Ctx, "%__prot");
         Bind_Protected_Components (Ctx, Spec, "%__prot");
         if EI.Is_Family and then Node_Valid (ERec.C1) then
            Bind_Entry_Family_Index (Ctx, ERec.C1, EI, "%__slot");
         end if;
         if Node_Valid (ERec.C2) then
            -- RM 9.5.3(7): Trap any exception raised while evaluating a barrier and
            -- return 2 so the runtime propagates Program_Error to all current callers!
            declare
               L_BExc : constant String := Next_Label (Ctx.E, "pb_exc");
               BExn   : constant String := Next_Reg (Ctx.E, "pbexn");
            begin
               Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (L_BExc),
                   Current_Exn   => Null_Unbounded_String,
                   In_Handler    => False,
                   Cleanup_Depth => Cleanup_Depth (Ctx)));
               declare
                  BV   : constant Expr_Val := Emit_Expr (Ctx, ERec.C2);
                  B8   : constant String := Emit_Int_Convert (Ctx, To_String (BV.Reg), To_String (BV.Pir_Type), "i8", True);
                  Norm : constant String := Next_Reg (Ctx.E, "pbn");
               begin
                  Emit_Inst (Ctx.E, Norm & " = cmp_ne.i8 " & B8 & ", 0");
                  Emit_Term (Ctx.E, "ret " & Norm);
               end;
               Handler_Vecs.Delete_Last (Ctx.Handlers);

               Emit_Label (Ctx.E, L_BExc, BExn & ": ptr");
               Emit_Term (Ctx.E, "ret 2");
            end;
         else
            Emit_Term (Ctx.E, "ret 1");
         end if;
         End_Func (Ctx.E, Saved_B);

         -- 2. Emit entry body function:
         --    export func @ada_pe_<name>(%__prot: ptr, %__pkt: ptr, %__slot: i32, %__exc_out: ptr) -> i32 cc "c"
         Reset_Subp_State (Ctx);
         Node_Int_Maps.Clear (Ctx.Label_Cleanups);
         Begin_Func (Ctx.E, Saved_E,
           "export func " & To_String (EI.Body_Fn)
           & "(%__prot: ptr, %__pkt: ptr, %__slot: i32, %__exc_out: ptr) -> i32 cc ""c""");
         Ctx.Cur_Subp_Node := EBody;
         Ctx.Cur_Prot_Reg  := To_Unbounded_String ("%__prot");
         Ctx.Cur_Is_Func   := False;

         Load_Prot_Enclosing_SL (Ctx, "%__prot");
         Bind_Protected_Components (Ctx, Spec, "%__prot");
         if EI.Is_Family and then Node_Valid (ERec.C1) then
            Bind_Entry_Family_Index (Ctx, ERec.C1, EI, "%__slot");
         end if;
         if EI.Has_Params then
            Bind_Entry_Params_From_Packet (Ctx, ERec.L2, To_String (EI.Pkt_Type), "%__pkt");
         end if;

         -- Catch-all landing pad copies escaped exception occurrence (272B) into %__exc_out and returns 1
         declare
            L_Exc : constant String := Next_Label (Ctx.E, "pe_exc");
            EExn  : constant String := Next_Reg (Ctx.E, "peexn");
         begin
            Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (L_Exc),
                Current_Exn   => Null_Unbounded_String,
                In_Handler    => False,
                Cleanup_Depth => Cleanup_Depth (Ctx)));
            Emit_Block_Body (Ctx, ERec.L3, ERec.L4, ERec.L5, Is_Subp => False);
            if not Is_Terminated (Ctx.E) then
               Emit_Copy_Outs (Ctx);
               Emit_Term (Ctx.E, "ret 0");
            end if;
            Handler_Vecs.Delete_Last (Ctx.Handlers);

            Emit_Label (Ctx.E, L_Exc, EExn & ": ptr");
            Emit_Inst (Ctx.E, "memcpy %__exc_out, " & EExn & ", 272, align 8");
            Emit_Term (Ctx.E, "ret 1");
         end;
         End_Func (Ctx.E, Saved_E);

         Restore_Subp_State (Ctx, Snap);
         Ctx.Label_Cleanups := Saved_Labels;

         -- Record barrier/body functions in slots (for all family indices)
         declare
            Count : Natural := 1;
         begin
            if EI.Is_Family and then EI.Fam_Hi >= EI.Fam_Lo then
               Count := Natural (EI.Fam_Hi - EI.Fam_Lo + 1);
            end if;
            while Natural (Slot_Vecs.Length (Slots)) < EI.Base_Idx + Count loop
               Slot_Vecs.Append (Slots, (Null_Unbounded_String, Null_Unbounded_String));
            end loop;
            for K in 0 .. Count - 1 loop
               Slot_Vecs.Replace_Element (Slots, EI.Base_Idx + K, (EI.Barrier_Fn, EI.Body_Fn));
            end loop;
         end;
      end Emit_Prot_Entry_Body;
   begin
      if not Node_Valid (Spec) then
         Spec := Body_Node;
      end if;
      Spec := Resolve_Prot_Decl (Spec);
      if not Prot_CG_Maps.Contains (Ctx.Prots, Spec) then
         Register_Protected_Spec (Ctx, Spec);
      end if;
      PInfo := Prot_CG_Maps.Element (Ctx.Prots, Spec);

      -- Pre-map all protected sibling subprograms to their non-locking internal symbols
      -- so internal calls from sibling operations, barriers, and entries never deadlock!
      for I in 1 .. List_Length (Op_List) loop
         declare
            Item : constant Node_Id := List_Item (Op_List, I);
            IRec : constant Node_Rec := Get_Node (Item);
         begin
            if IRec.Elem_Kind = A_Declaration
              and then (IRec.Decl_Kind = A_Procedure_Body_Declaration or else IRec.Decl_Kind = A_Function_Body_Declaration)
            then
               declare
                  Pub_SI : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Item);
                  Int_S  : constant String := "@__ada_pn_" & Strip_At (To_String (Pub_SI.Pir_Name));
                  Int_SI : Subp_Info := Pub_SI;
                  SKey   : Node_Id := Item;
                  DKey   : Node_Id;
               begin
                  if Node_Valid (Pub_SI.Decl_Node) then
                     SKey := Pub_SI.Decl_Node;
                  end if;
                  DKey := First_Def_Name (SKey);
                  Int_SI.Pir_Name := To_Unbounded_String (Int_S);
                  Saved_Op_Vecs.Append (Saved_Ops, (Spec_Key => SKey,
                      Body_Key => Item,
                      Def_Key  => DKey,
                      Pub_Info => Pub_SI,
                      Int_Sym  => To_Unbounded_String (Int_S)));
                  Subp_Maps.Include (Ctx.Subps, SKey, Int_SI);
                  if Item /= SKey then
                     Subp_Maps.Include (Ctx.Subps, Item, Int_SI);
                  end if;
                  if Node_Valid (DKey) then
                     Subp_Maps.Include (Ctx.Subps, DKey, Int_SI);
                  end if;
               end;
            end if;
         end;
      end loop;

      declare
         Op_Cursor : Natural := 0;
      begin
         for I in 1 .. List_Length (Op_List) loop
            declare
               Item : constant Node_Id := List_Item (Op_List, I);
               IRec : constant Node_Rec := Get_Node (Item);
            begin
               if IRec.Elem_Kind = A_Declaration then
                  case IRec.Decl_Kind is
                     when A_Procedure_Body_Declaration =>
                        declare
                           SE : constant Saved_Op_Entry := Saved_Op_Vecs.Element (Saved_Ops, Op_Cursor);
                        begin
                           Op_Cursor := Op_Cursor + 1;
                           Emit_Prot_Subprogram
                             (Item, Is_Func => False,
                              Pub_Sym => To_String (SE.Pub_Info.Pir_Name),
                              Int_Sym => To_String (SE.Int_Sym));
                        end;
                     when A_Function_Body_Declaration =>
                        declare
                           SE : constant Saved_Op_Entry := Saved_Op_Vecs.Element (Saved_Ops, Op_Cursor);
                        begin
                           Op_Cursor := Op_Cursor + 1;
                           Emit_Prot_Subprogram
                             (Item, Is_Func => True,
                              Pub_Sym => To_String (SE.Pub_Info.Pir_Name),
                              Int_Sym => To_String (SE.Int_Sym));
                        end;
                     when An_Entry_Body_Declaration =>
                        Emit_Prot_Entry_Body (Item);
                     when others =>
                        A95_CG_Stmt.Decls.Emit_Decl_Item (Ctx, Item, Is_Global => True, Export_All => False);
                  end case;
               end if;
            end;
         end loop;
      end;

      -- Restore public locking symbols in Ctx.Subps for external callers!
      for SE_Idx in 0 .. Natural (Saved_Op_Vecs.Length (Saved_Ops)) - 1 loop
         declare
            SE : constant Saved_Op_Entry := Saved_Op_Vecs.Element (Saved_Ops, SE_Idx);
         begin
            Subp_Maps.Include (Ctx.Subps, SE.Spec_Key, SE.Pub_Info);
            if SE.Body_Key /= SE.Spec_Key then
               Subp_Maps.Include (Ctx.Subps, SE.Body_Key, SE.Pub_Info);
            end if;
            if Node_Valid (SE.Def_Key) then
               Subp_Maps.Include (Ctx.Subps, SE.Def_Key, SE.Pub_Info);
            end if;
         end;
      end loop;

      -- Emit global barrier table and entry body table
      declare
         BTbl : Unbounded_String;
         ETbl : Unbounded_String;
      begin
         if Slot_Vecs.Is_Empty (Slots) then
            BTbl := To_Unbounded_String ("ptr null");
            ETbl := To_Unbounded_String ("ptr null");
         else
            for I in 0 .. Natural (Slot_Vecs.Length (Slots)) - 1 loop
               if I > 0 then
                  Append (BTbl, ", ");
                  Append (ETbl, ", ");
               end if;
               if Length (Slot_Vecs.Element (Slots, I).Barrier_Sym) > 0 then
                  Append (BTbl, "ptr " & To_String (Slot_Vecs.Element (Slots, I).Barrier_Sym));
               else
                  Append (BTbl, "ptr null");
               end if;
               if Length (Slot_Vecs.Element (Slots, I).Body_Sym) > 0 then
                  Append (ETbl, "ptr " & To_String (Slot_Vecs.Element (Slots, I).Body_Sym));
               else
                  Append (ETbl, "ptr null");
               end if;
            end loop;
         end if;

         Add_Data_Decl (Ctx.E, To_String (PInfo.Barrier_Tbl),
           "export " & To_String (PInfo.Barrier_Tbl) & " = data align 8 { " & To_String (BTbl) & " }");
         Add_Data_Decl (Ctx.E, To_String (PInfo.Body_Tbl),
           "export " & To_String (PInfo.Body_Tbl) & " = data align 8 { " & To_String (ETbl) & " }");
      end;
   end Emit_Protected_Body;

   procedure Emit_Init_Protected (Ctx : A95_CG_State.Context; Obj_Ptr : String; Prot_Type : Node_Id) is
      PDecl : constant Node_Id := Resolve_Prot_Decl (Prot_Type);
      PInfo : Prot_CG_Info;
      BT_R  : constant String := Next_Reg (Ctx.E, "pbt");
      ET_R  : constant String := Next_Reg (Ctx.E, "pet");
      SL_S  : constant String := Next_Reg (Ctx.E, "psls");
      Hdr_R : Unbounded_String;
   begin
      if not Node_Valid (PDecl) then
         return;
      end if;
      Ensure_Master_Runs_First_On_Unwind (Ctx);
      if not Prot_CG_Maps.Contains (Ctx.Prots, PDecl) then
         Register_Protected_Spec (Ctx, PDecl);
      end if;
      PInfo := Prot_CG_Maps.Element (Ctx.Prots, PDecl);

      -- Zero-initialize protected object storage, preserving any discriminant slots
      -- already written by an allocator (`new Prot_Type(Disc)`) when Prot_Type has no constraint.
      declare
         Preserve_Discs : constant Boolean :=
           Has_Known_Discriminants (PDecl) and then not Node_Valid (Find_Disc_Constraint (Prot_Type));
      begin
         if Preserve_Discs then
            declare
               DSlots   : Disc_Slot_Vecs.Vector;
               DSize    : Natural;
               Disc_End : Natural := 16;
            begin
               Collect_Disc_Slots (Ctx, PDecl, Use_Fields => True, Slots => DSlots, Tot_Size => DSize);
               pragma Unreferenced (DSize);
               for K in 1 .. Natural (Disc_Slot_Vecs.Length (DSlots)) loop
                  declare
                     S   : constant Disc_Slot_Rec := Disc_Slot_Vecs.Element (DSlots, K);
                     DTI : constant Type_Info := Get_Type_Info (Ctx, S.Disc_Type);
                     DSz : constant Natural := Natural'Max (1, Elem_Storage_Size (DTI));
                  begin
                     if S.Byte_Off + DSz > Disc_End then
                        Disc_End := S.Byte_Off + DSz;
                     end if;
                  end;
               end loop;
               Emit_Inst (Ctx.E, "memset " & Obj_Ptr & ", 0, 16, align 8");
               if PInfo.Data_Size > Disc_End then
                  declare
                     Tail_P : constant String := Next_Reg (Ctx.E, "pzt");
                  begin
                     Emit_Inst (Ctx.E, Tail_P & " = ptr_add.i64 " & Obj_Ptr & ", " & Img (Disc_End));
                     Emit_Inst (Ctx.E, "memset " & Tail_P & ", 0, " & Img (PInfo.Data_Size - Disc_End) & ", align 1");
                  end;
               end if;
            end;
         else
            Emit_Inst (Ctx.E, "memset " & Obj_Ptr & ", 0, " & Img (PInfo.Data_Size) & ", align 8");
         end if;
      end;

      -- Typed extern tables [N x ptr] (Ch9 C10, Ch1012 C11)
      declare
         Tbl_N : constant Natural := Natural'Max (1, PInfo.Num_Entries);
      begin
         Add_Data_Decl (Ctx.E, To_String (PInfo.Barrier_Tbl),
           "extern " & To_String (PInfo.Barrier_Tbl) & " = data [" & Img (Tbl_N) & " x ptr]");
         Add_Data_Decl (Ctx.E, To_String (PInfo.Body_Tbl),
           "extern " & To_String (PInfo.Body_Tbl) & " = data [" & Img (Tbl_N) & " x ptr]");
      end;

      Emit_Inst (Ctx.E, BT_R & " = addr " & To_String (PInfo.Barrier_Tbl));
      Emit_Inst (Ctx.E, ET_R & " = addr " & To_String (PInfo.Body_Tbl));

      Emit_Call_Or_Invoke (Ctx, "@__ada_prot_create",
        Obj_Ptr & ", " & Img (PInfo.Num_Entries) & ", " & BT_R & ", " & ET_R,
        "ptr", Hdr_R);

      -- Offset 0: runtime protected header pointer
      Emit_Inst (Ctx.E, "store.ptr " & To_String (Hdr_R) & ", " & Obj_Ptr & ", align 8");

      -- Offset 8: hidden enclosing static-link pointer (Ch9 C9)
      declare
         Encl_SL : Unbounded_String := To_Unbounded_String ("null");
      begin
         if Length (Ctx.Cur_Frame_Reg) > 0 then
            Encl_SL := Ctx.Cur_Frame_Reg;
         elsif Length (Ctx.Cur_SL_Reg) > 0 then
            Encl_SL := Ctx.Cur_SL_Reg;
         end if;
         Emit_Inst (Ctx.E, SL_S & " = ptr_add.i64 " & Obj_Ptr & ", 8");
         Emit_Inst (Ctx.E, "store.ptr " & To_String (Encl_SL) & ", " & SL_S & ", align 8");
      end;

      -- Initialize protected discriminants BEFORE private components (Ch9 C7)
      if Has_Known_Discriminants (PDecl) then
         declare
            DSlots : Disc_Slot_Vecs.Vector;
            DSize  : Natural;
         begin
            Collect_Disc_Slots (Ctx, PDecl, Use_Fields => True, Slots => DSlots, Tot_Size => DSize);
            Emit_Store_Disc_Values (Ctx, Obj_Ptr, Prot_Type, DSlots);
            Bind_Disc_Slots (Ctx, Obj_Ptr, DSlots);
         end;
      end if;

      -- Initialize private components with default expressions if any
      declare
         PDef   : constant Node_Id := Prot_Def_Of (PDecl);
         Offset : Natural := 16;
      begin
         if Node_Valid (PDef) then
            declare
               Priv_Items : constant List_Slice := Get_Node (PDef).L2;
            begin
               for I in 1 .. List_Length (Priv_Items) loop
                  declare
                     Item : constant Node_Id := List_Item (Priv_Items, I);
                     IRec : constant Node_Rec := Get_Node (Item);
                  begin
                     if IRec.Elem_Kind = A_Declaration and then IRec.Decl_Kind = A_Component_Declaration then
                        for J in 1 .. List_Length (IRec.L1) loop
                           declare
                              DN   : constant Node_Id := List_Item (IRec.L1, J);
                              CT   : constant Node_Id := Param_Ada_Type (Item, DN);
                              TI   : constant Type_Info := Get_Type_Info (Ctx, CT);
                              Al   : constant Natural := Natural'Max (1, TI.Align);
                              Key  : constant Unsigned_64 := Make_Pair_Key (PDecl, DN);
                              BOff : Natural;
                              CPtr : constant String := Next_Reg (Ctx.E, "pcini");
                           begin
                              if Field_Maps.Contains (Ctx.Fields, Key) then
                                 BOff := Field_Maps.Element (Ctx.Fields, Key).Byte_Offset;
                              else
                                 if Al > 1 and then (Offset mod Al) /= 0 then
                                    Offset := Offset + (Al - (Offset mod Al));
                                 end if;
                                 BOff := Offset;
                                 Offset := Offset + Natural'Max (1, TI.Byte_Size);
                              end if;
                              Emit_Inst (Ctx.E, CPtr & " = ptr_add.i64 " & Obj_Ptr & ", " & Img (BOff));
                              if Node_Valid (IRec.C2) then
                                 declare
                                    IV : constant Expr_Val := Emit_Expr (Ctx, IRec.C2, CT);
                                 begin
                                    if TI.Kind = TK_Scalar then
                                       declare
                                          PTy : constant String := To_String (TI.Pir_Type);
                                          CV  : constant String :=
                                            Emit_Typed_Scalar_Convert (Ctx, To_String (IV.Reg), IV.Ada_Type, To_String (IV.Pir_Type), CT, PTy);
                                       begin
                                          Emit_Inst (Ctx.E, "store." & PTy & " " & CV & ", " & CPtr & ", align " & Img (Al));
                                       end;
                                    else
                                       A95_CG_Expr.Composite.Emit_Copy_Composite (Ctx, CPtr, IV, CT, Is_Assign => False);
                                    end if;
                                 end;
                              else
                                 A95_CG_Expr.Composite.Emit_Default_Init (Ctx, CPtr, CT);
                              end if;
                           end;
                        end loop;
                     end if;
                  end;
               end loop;
            end;
         end if;
      end;

      -- RM 9.4(20): Register protected object finalizer AFTER private components so
      -- LIFO finalization cancels queued entry calls with Program_Error BEFORE any
      -- controlled private components are finalized!
      if Length (Ctx.Cur_Fin_Reg) > 0 and then not Is_Terminated (Ctx.E) then
         declare
            Fn_R : constant String := Next_Reg (Ctx.E, "pfinfn");
         begin
            Emit_Inst (Ctx.E, Fn_R & " = addr @__ada_prot_fin_obj");
            Emit_Call_Or_Invoke (Ctx, "@__ada_fin_register",
              To_String (Ctx.Cur_Fin_Reg) & ", " & Obj_Ptr & ", " & Fn_R,
              Nounwind => True);
         end;
      end if;
   end Emit_Init_Protected;

   -- =========================================================================
   -- Concurrency Statements
   -- =========================================================================

   procedure Emit_Accept_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec     : constant Node_Rec := Get_Node (Stmt);
      EI       : Entry_CG_Info;
      Found_EI : Boolean := False;
      Self_R   : Unbounded_String := Ctx.Cur_Task_Reg;
      EIdx_R   : Unbounded_String := To_Unbounded_String ("0");
      Pkt_Slot : constant String := Next_Reg (Ctx.E, "apkt_s");
      Call_R   : Unbounded_String;
      Pkt_R    : constant String := Next_Reg (Ctx.E, "apkt");
   begin
      if Length (Self_R) = 0 then
         Emit_Call_Or_Invoke (Ctx, "@__ada_task_self", "", "ptr", Self_R, Nounwind => True);
      end if;
      Find_Entry_Info (Ctx, SRec.C1, EI, Found_EI);
      if Found_EI then
         EIdx_R := To_Unbounded_String (Emit_Entry_Idx_I32 (Ctx, SRec.C1, EI, SRec.C2));
      end if;

      Emit_Entry_Alloca (Ctx.E, Pkt_Slot & " = alloca ptr, align 8");
      Emit_Call_Or_Invoke (Ctx, "@__ada_accept_begin",
        To_String (Self_R) & ", " & To_String (EIdx_R) & ", " & Pkt_Slot,
        "ptr", Call_R);
      Emit_Inst (Ctx.E, Pkt_R & " = load.ptr " & Pkt_Slot & ", align 8");

      Emit_Accept_Core (Ctx, Stmt, To_String (Self_R), Pkt_R, To_String (Call_R));
   end Emit_Accept_Stmt;

   procedure Emit_Entry_Call_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec       : constant Node_Rec := Get_Node (Stmt);
      Target_Ptr : Unbounded_String;
      EI         : Entry_CG_Info;
      Found_EI   : Boolean := False;
      Idx_I32    : Unbounded_String;
      Copybacks  : Out_Copyback_Vecs.Vector;
      Pkt_R      : Unbounded_String;
      Entry_Decl : Node_Id := Nil_Node_Id;
   begin
      Resolve_Entry_Call_Target (Ctx, Stmt, Target_Ptr, EI, Found_EI, Idx_I32, Entry_Decl);
      if not Found_EI or else Length (Target_Ptr) = 0 then
         return;
      end if;

      if Node_Valid (Entry_Decl) and then EI.Has_Params then
         Pack_Entry_Args (Ctx, Entry_Decl, To_String (EI.Pkt_Type), SRec.L1, Copybacks, Pkt_R);
      else
         Pkt_R := To_Unbounded_String ("null");
      end if;

      if EI.Is_Protected then
         declare
            Hdr : constant String := Next_Reg (Ctx.E, "pehdr");
         begin
            Emit_Inst (Ctx.E, Hdr & " = load.ptr " & To_String (Target_Ptr) & ", align 8");
            Emit_Call_Or_Invoke (Ctx, "@__ada_prot_entry_call",
              Hdr & ", " & To_String (Idx_I32) & ", " & To_String (Pkt_R));
         end;
      else
         Emit_Call_Or_Invoke (Ctx, "@__ada_entry_call",
           To_String (Target_Ptr) & ", " & To_String (Idx_I32) & ", " & To_String (Pkt_R));
      end if;

      Emit_Copybacks (Ctx, Copybacks);
   end Emit_Entry_Call_Stmt;

   -- Helper to emit a timed or conditional entry call returning i32 (non-zero = accepted).
   -- RM 9.7.2(4): When Is_Timed and Dly_Stmt is valid, evaluates entry target, index, and
   -- parameters FIRST, then evaluates the delay expression before issuing the call!
   procedure Emit_Try_Entry_Call
     (Ctx        : A95_CG_State.Context;
      Call_Stmt  : Node_Id;
      Is_Timed   : Boolean;
      Dly_Stmt   : Node_Id;
      Copybacks  : out Out_Copyback_Vecs.Vector;
      Res_Out    : out Unbounded_String)
   is
      SRec       : constant Node_Rec := Get_Node (Call_Stmt);
      Target_Ptr : Unbounded_String;
      EI         : Entry_CG_Info;
      Found_EI   : Boolean := False;
      Idx_I32    : Unbounded_String;
      Pkt_R      : Unbounded_String;
      Delay_Ns   : Unbounded_String := To_Unbounded_String ("0");
      Res        : Unbounded_String;
      Entry_Decl : Node_Id := Nil_Node_Id;
   begin
      Out_Copyback_Vecs.Clear (Copybacks);
      Resolve_Entry_Call_Target (Ctx, Call_Stmt, Target_Ptr, EI, Found_EI, Idx_I32, Entry_Decl);
      if not Found_EI or else Length (Target_Ptr) = 0 then
         Res_Out := To_Unbounded_String ("0");
         return;
      end if;

      if Node_Valid (Entry_Decl) and then EI.Has_Params then
         Pack_Entry_Args (Ctx, Entry_Decl, To_String (EI.Pkt_Type), SRec.L1, Copybacks, Pkt_R);
      else
         Pkt_R := To_Unbounded_String ("null");
      end if;

      if Is_Timed and then Node_Valid (Dly_Stmt) then
         if Get_Node (Dly_Stmt).Stmt_Kind = A_Delay_Relative_Statement then
            Delay_Ns := To_Unbounded_String (Emit_Duration_Ns (Ctx, Get_Node (Dly_Stmt).C1));
         else
            Delay_Ns := To_Unbounded_String (Emit_Delay_Until_Rel_Ns (Ctx, Get_Node (Dly_Stmt).C1));
         end if;
      end if;

      if EI.Is_Protected then
         declare
            Hdr : constant String := Next_Reg (Ctx.E, "pthdr");
         begin
            Emit_Inst (Ctx.E, Hdr & " = load.ptr " & To_String (Target_Ptr) & ", align 8");
            if Is_Timed then
               Emit_Call_Or_Invoke (Ctx, "@__ada_prot_entry_call_timed",
                 Hdr & ", " & To_String (Idx_I32) & ", " & To_String (Pkt_R) & ", " & To_String (Delay_Ns),
                 "i32", Res);
            else
               Emit_Call_Or_Invoke (Ctx, "@__ada_prot_entry_call_cond",
                 Hdr & ", " & To_String (Idx_I32) & ", " & To_String (Pkt_R),
                 "i32", Res);
            end if;
         end;
      else
         if Is_Timed then
            Emit_Call_Or_Invoke (Ctx, "@__ada_entry_call_timed",
              To_String (Target_Ptr) & ", " & To_String (Idx_I32) & ", " & To_String (Pkt_R) & ", " & To_String (Delay_Ns),
              "i32", Res);
         else
            Emit_Call_Or_Invoke (Ctx, "@__ada_entry_call_cond",
              To_String (Target_Ptr) & ", " & To_String (Idx_I32) & ", " & To_String (Pkt_R),
              "i32", Res);
         end if;
      end if;

      Res_Out := Res;
   end Emit_Try_Entry_Call;

   procedure Emit_Rest_Of_Stmts (Ctx : A95_CG_State.Context; Stmts : List_Slice; Skip_First : Node_Id) is
      Past : Boolean := False;
   begin
      for I in 1 .. List_Length (Stmts) loop
         declare
            S : constant Node_Id := List_Item (Stmts, I);
         begin
            if not Past then
               if S = Skip_First then
                  Past := True;
               end if;
            else
               Emit_Stmt (Ctx, S);
            end if;
         end;
      end loop;
   end Emit_Rest_Of_Stmts;

   function First_Stmt_In (Stmts : List_Slice) return Node_Id is
   begin
      for I in 1 .. List_Length (Stmts) loop
         declare
            S : constant Node_Id := List_Item (Stmts, I);
         begin
            if Node_Valid (S) and then Get_Node (S).Elem_Kind = A_Statement then
               return S;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end First_Stmt_In;

   procedure Emit_Select_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec  : constant Node_Rec := Get_Node (Stmt);
      Paths : constant List_Slice := SRec.L1;
   begin
      case SRec.Stmt_Kind is
         when A_Selective_Accept_Statement =>
            declare
               type Arm_Rec is record
                  Guard    : Node_Id := Nil_Node_Id;
                  First_S  : Node_Id := Nil_Node_Id;
                  Stmts    : List_Slice := Empty_Slice;
                  Alt_Kind : Natural := 0; -- 1=accept, 2=delay, 3=terminate
                  Arm_Lbl  : Unbounded_String;
               end record;
               package Arm_Vecs is new A95_Containers.Vectors (Natural, Arm_Rec);
               Arms       : Arm_Vecs.Vector;
               Has_Else   : Boolean := False;
               Else_Stmts : List_Slice := Empty_Slice;
               Self_R     : Unbounded_String := Ctx.Cur_Task_Reg;
            begin
               if Length (Self_R) = 0 then
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_self", "", "ptr", Self_R, Nounwind => True);
               end if;

               for I in 1 .. List_Length (Paths) loop
                  declare
                     P    : constant Node_Id := List_Item (Paths, I);
                     PRec : constant Node_Rec := Get_Node (P);
                  begin
                     if PRec.Path_Kind = An_Else_Path then
                        Has_Else   := True;
                        Else_Stmts := PRec.L1;
                     elsif PRec.Path_Kind = A_Select_Path or else PRec.Path_Kind = An_Or_Path then
                        declare
                           A  : Arm_Rec;
                           FS : constant Node_Id := First_Stmt_In (PRec.L1);
                        begin
                           A.Guard   := PRec.C1;
                           A.First_S := FS;
                           A.Stmts   := PRec.L1;
                           A.Arm_Lbl := To_Unbounded_String (Next_Label (Ctx.E, "sel_a"));
                           if Node_Valid (FS) then
                              case Get_Node (FS).Stmt_Kind is
                                 when An_Accept_Statement =>
                                    A.Alt_Kind := 1;
                                 when A_Delay_Relative_Statement | A_Delay_Until_Statement =>
                                    A.Alt_Kind := 2;
                                 when A_Terminate_Alternative_Statement =>
                                    A.Alt_Kind := 3;
                                 when others =>
                                    A.Alt_Kind := 0;
                              end case;
                           end if;
                           Arm_Vecs.Append (Arms, A);
                        end;
                     end if;
                  end;
               end loop;

               declare
                  NArm     : constant Natural := Natural (Arm_Vecs.Length (Arms));
                  Alloc_N  : constant Natural := Natural'Max (1, NArm);
                  AK_Arr   : constant String := Next_Reg (Ctx.E, "sak");
                  EI_Arr   : constant String := Next_Reg (Ctx.E, "sei");
                  DL_Arr   : constant String := Next_Reg (Ctx.E, "sdl");
                  Pkt_Slot : constant String := Next_Reg (Ctx.E, "spk");
                  Cal_Slot : constant String := Next_Reg (Ctx.E, "scl");
                  Chosen   : Unbounded_String;
                  L_End    : constant String := Next_Label (Ctx.E, "sel_end");
                  L_Else   : constant String := Next_Label (Ctx.E, "sel_els");
                  L_Term   : constant String := Next_Label (Ctx.E, "sel_trm");
                  Sw_Str   : Unbounded_String;
               begin
                  Emit_Entry_Alloca (Ctx.E, AK_Arr & " = alloca [" & Img (Alloc_N) & " x i32], align 4");
                  Emit_Entry_Alloca (Ctx.E, EI_Arr & " = alloca [" & Img (Alloc_N) & " x i32], align 4");
                  Emit_Entry_Alloca (Ctx.E, DL_Arr & " = alloca [" & Img (Alloc_N) & " x i64], align 8");
                  Emit_Entry_Alloca (Ctx.E, Pkt_Slot & " = alloca ptr, align 8");
                  Emit_Entry_Alloca (Ctx.E, Cal_Slot & " = alloca ptr, align 8");

                  -- Pass 1: evaluate all guards (RM 9.7.1)
                  for I in 0 .. NArm - 1 loop
                     declare
                        A  : constant Arm_Rec := Arm_Vecs.Element (Arms, I);
                        KP : constant String := Next_Reg (Ctx.E, "sakp");
                        EP : constant String := Next_Reg (Ctx.E, "seip");
                        DP : constant String := Next_Reg (Ctx.E, "sdlp");
                     begin
                        Emit_Inst (Ctx.E, KP & " = elem_ptr i32, " & AK_Arr & ", " & Img (I));
                        Emit_Inst (Ctx.E, EP & " = elem_ptr i32, " & EI_Arr & ", " & Img (I));
                        Emit_Inst (Ctx.E, DP & " = elem_ptr i64, " & DL_Arr & ", " & Img (I));
                        Emit_Inst (Ctx.E, "store.i32 0, " & EP & ", align 4");
                        Emit_Inst (Ctx.E, "store.i64 0, " & DP & ", align 8");
                        if Node_Valid (A.Guard) then
                           declare
                              GV  : constant Expr_Val := Emit_Expr (Ctx, A.Guard);
                              G8  : constant String := Emit_Int_Convert (Ctx, To_String (GV.Reg), To_String (GV.Pir_Type), "i8", True);
                              Sel : constant String := Next_Reg (Ctx.E, "saks");
                           begin
                              Emit_Inst (Ctx.E, Sel & " = select.i32 " & G8 & ", " & Img (A.Alt_Kind) & ", 0");
                              Emit_Inst (Ctx.E, "store.i32 " & Sel & ", " & KP & ", align 4");
                           end;
                        else
                           Emit_Inst (Ctx.E, "store.i32 " & Img (A.Alt_Kind) & ", " & KP & ", align 4");
                        end if;
                     end;
                  end loop;

                  -- Pass 2: evaluate entry indices / delay durations for open alternatives
                  for I in 0 .. NArm - 1 loop
                     declare
                        A : constant Arm_Rec := Arm_Vecs.Element (Arms, I);
                     begin
                        if A.Alt_Kind = 1 or else A.Alt_Kind = 2 then
                           declare
                              KP    : constant String := Next_Reg (Ctx.E, "sk2");
                              EP    : constant String := Next_Reg (Ctx.E, "se2");
                              DP    : constant String := Next_Reg (Ctx.E, "sd2");
                              L_Opn : constant String := Next_Label (Ctx.E, "sgo");
                              L_Cls : constant String := Next_Label (Ctx.E, "sgc");
                           begin
                              Emit_Inst (Ctx.E, KP & " = elem_ptr i32, " & AK_Arr & ", " & Img (I));
                              Emit_Inst (Ctx.E, EP & " = elem_ptr i32, " & EI_Arr & ", " & Img (I));
                              Emit_Inst (Ctx.E, DP & " = elem_ptr i64, " & DL_Arr & ", " & Img (I));
                              if Node_Valid (A.Guard) then
                                 declare
                                    KV  : constant String := Next_Reg (Ctx.E, "skv");
                                    Opn : constant String := Next_Reg (Ctx.E, "sop");
                                 begin
                                    Emit_Inst (Ctx.E, KV & " = load.i32 " & KP & ", align 4");
                                    Emit_Inst (Ctx.E, Opn & " = cmp_ne.i32 " & KV & ", 0");
                                    Emit_Term (Ctx.E, "br " & Opn & ", " & L_Opn & ", " & L_Cls);
                                    Emit_Label (Ctx.E, L_Opn);
                                 end;
                              end if;

                              if A.Alt_Kind = 1 then
                                 declare
                                    ARec     : constant Node_Rec := Get_Node (A.First_S);
                                    EI       : Entry_CG_Info;
                                    Found_EI : Boolean := False;
                                    IdxR     : Unbounded_String := To_Unbounded_String ("0");
                                 begin
                                    Find_Entry_Info (Ctx, ARec.C1, EI, Found_EI);
                                    if Found_EI then
                                       IdxR := To_Unbounded_String (Emit_Entry_Idx_I32 (Ctx, ARec.C1, EI, ARec.C2));
                                    end if;
                                    Emit_Inst (Ctx.E, "store.i32 " & To_String (IdxR) & ", " & EP & ", align 4");
                                 end;
                              else
                                 declare
                                    DRec : constant Node_Rec := Get_Node (A.First_S);
                                    Ns   : Unbounded_String;
                                 begin
                                    if DRec.Stmt_Kind = A_Delay_Relative_Statement then
                                       Ns := To_Unbounded_String (Emit_Duration_Ns (Ctx, DRec.C1));
                                    else
                                       -- Delay until: compute abs_ns - now_ns (wall or monotonic clock)
                                       Ns := To_Unbounded_String (Emit_Delay_Until_Rel_Ns (Ctx, DRec.C1));
                                    end if;
                                    Emit_Inst (Ctx.E, "store.i64 " & To_String (Ns) & ", " & DP & ", align 8");
                                 end;
                              end if;

                              if Node_Valid (A.Guard) then
                                 Emit_Term (Ctx.E, "jmp " & L_Cls);
                                 Emit_Label (Ctx.E, L_Cls);
                              end if;
                           end;
                        end if;
                     end;
                  end loop;

                  Emit_Call_Or_Invoke (Ctx, "@__ada_select_wait",
                    To_String (Self_R) & ", " & Img (NArm) & ", " &
                    AK_Arr & ", " & EI_Arr & ", " & DL_Arr & ", " &
                    A95_Containers.Sel_Str (Has_Else, "1", "0") & ", " & Pkt_Slot & ", " & Cal_Slot,
                    "i32", Chosen);

                  Append (Sw_Str, "-2 -> " & L_Term);
                  if Has_Else then
                     Append (Sw_Str, ", -1 -> " & L_Else);
                  end if;
                  for I in 0 .. NArm - 1 loop
                     Append (Sw_Str, ", " & Img (I) & " -> " & To_String (Arm_Vecs.Element (Arms, I).Arm_Lbl));
                  end loop;
                  Emit_Term (Ctx.E,
                    "switch.i32 " & To_String (Chosen) & ", default " & L_End & " [ " & To_String (Sw_Str) & " ]");

                  -- Terminate alternative chosen (RM 9.9(2): T'Callable is False during finalization)
                  Emit_Label (Ctx.E, L_Term);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_body_completed", To_String (Self_R), Nounwind => True);
                  Emit_Unwind_To (Ctx, 0);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_task_completed", To_String (Self_R), Nounwind => True);
                  Emit_Term (Ctx.E, "ret");

                  -- Else alternative chosen
                  if Has_Else then
                     Emit_Label (Ctx.E, L_Else);
                     Emit_Stmt_List (Ctx, Else_Stmts);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & L_End);
                     end if;
                  end if;

                  -- Individual select arms
                  for I in 0 .. NArm - 1 loop
                     declare
                        A : constant Arm_Rec := Arm_Vecs.Element (Arms, I);
                     begin
                        Emit_Label (Ctx.E, To_String (A.Arm_Lbl));
                        if A.Alt_Kind = 1 then
                           declare
                              PR : constant String := Next_Reg (Ctx.E, "spr");
                              CR : constant String := Next_Reg (Ctx.E, "scr");
                           begin
                              Emit_Inst (Ctx.E, PR & " = load.ptr " & Pkt_Slot & ", align 8");
                              Emit_Inst (Ctx.E, CR & " = load.ptr " & Cal_Slot & ", align 8");
                              Emit_Accept_Core (Ctx, A.First_S, To_String (Self_R), PR, CR);
                           end;
                        end if;
                        Emit_Rest_Of_Stmts (Ctx, A.Stmts, A.First_S);
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "jmp " & L_End);
                        end if;
                     end;
                  end loop;

                  Emit_Label (Ctx.E, L_End);
               end;
            end;

         when A_Timed_Entry_Call_Statement =>
            if List_Length (Paths) >= 2 then
               declare
                  P1        : constant Node_Rec := Get_Node (List_Item (Paths, 1));
                  P2        : constant Node_Rec := Get_Node (List_Item (Paths, 2));
                  Call_Stmt : constant Node_Id := First_Stmt_In (P1.L1);
                  Dly_Stmt  : constant Node_Id := First_Stmt_In (P2.L1);
                  Copybacks : Out_Copyback_Vecs.Vector;
                  Res_I32   : Unbounded_String;
                  Cond      : constant String := Next_Reg (Ctx.E, "tec_ok");
                  L_Ok      : constant String := Next_Label (Ctx.E, "tec_acc");
                  L_To      : constant String := Next_Label (Ctx.E, "tec_to");
                  L_End     : constant String := Next_Label (Ctx.E, "tec_end");
               begin
                  if Node_Valid (Call_Stmt) then
                     Emit_Try_Entry_Call (Ctx, Call_Stmt, Is_Timed => True, Dly_Stmt => Dly_Stmt, Copybacks => Copybacks, Res_Out => Res_I32);
                  else
                     Res_I32 := To_Unbounded_String ("0");
                  end if;

                  Emit_Inst (Ctx.E, Cond & " = cmp_ne.i32 " & To_String (Res_I32) & ", 0");
                  Emit_Term (Ctx.E, "br " & Cond & ", " & L_Ok & ", " & L_To);

                  Emit_Label (Ctx.E, L_Ok);
                  Emit_Copybacks (Ctx, Copybacks);
                  Emit_Rest_Of_Stmts (Ctx, P1.L1, Call_Stmt);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_End);
                  end if;

                  Emit_Label (Ctx.E, L_To);
                  Emit_Rest_Of_Stmts (Ctx, P2.L1, Dly_Stmt);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_End);
                  end if;

                  Emit_Label (Ctx.E, L_End);
               end;
            end if;

         when A_Conditional_Entry_Call_Statement =>
            if List_Length (Paths) >= 2 then
               declare
                  P1        : constant Node_Rec := Get_Node (List_Item (Paths, 1));
                  P2        : constant Node_Rec := Get_Node (List_Item (Paths, 2));
                  Call_Stmt : constant Node_Id := First_Stmt_In (P1.L1);
                  Copybacks : Out_Copyback_Vecs.Vector;
                  Res_I32   : Unbounded_String;
                  Cond      : constant String := Next_Reg (Ctx.E, "cec_ok");
                  L_Ok      : constant String := Next_Label (Ctx.E, "cec_acc");
                  L_Else    : constant String := Next_Label (Ctx.E, "cec_els");
                  L_End     : constant String := Next_Label (Ctx.E, "cec_end");
               begin
                  if Node_Valid (Call_Stmt) then
                     Emit_Try_Entry_Call (Ctx, Call_Stmt, Is_Timed => False, Dly_Stmt => Nil_Node_Id, Copybacks => Copybacks, Res_Out => Res_I32);
                  else
                     Res_I32 := To_Unbounded_String ("0");
                  end if;

                  Emit_Inst (Ctx.E, Cond & " = cmp_ne.i32 " & To_String (Res_I32) & ", 0");
                  Emit_Term (Ctx.E, "br " & Cond & ", " & L_Ok & ", " & L_Else);

                  Emit_Label (Ctx.E, L_Ok);
                  Emit_Copybacks (Ctx, Copybacks);
                  Emit_Rest_Of_Stmts (Ctx, P1.L1, Call_Stmt);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_End);
                  end if;

                  Emit_Label (Ctx.E, L_Else);
                  Emit_Stmt_List (Ctx, P2.L1);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Term (Ctx.E, "jmp " & L_End);
                  end if;

                  Emit_Label (Ctx.E, L_End);
               end;
            end if;

         when An_Asynchronous_Select_Statement =>
            if List_Length (Paths) >= 2 then
               declare
                  Trig_P  : constant Node_Rec := Get_Node (List_Item (Paths, 1));
                  Abort_P : constant Node_Rec := Get_Node (List_Item (Paths, 2));
                  Trig_S  : constant Node_Id := First_Stmt_In (Trig_P.L1);

                  procedure Emit_ATC_Abortable_Body
                    (Atc_Ptr     : String;
                     L_Trig_Post : String;
                     L_End       : String)
                  is
                     L_Pad     : constant String := Next_Label (Ctx.E, "atc_pad");
                     L_Done    : constant String := Next_Label (Ctx.E, "atc_dn");
                     L_Aborted : constant String := Next_Label (Ctx.E, "atc_ab");
                     L_Other   : constant String := Next_Label (Ctx.E, "atc_ot");
                     Atc_Exn   : constant String := Next_Reg (Ctx.E, "aexn");
                     Exc_Id    : Unbounded_String;
                     Abt_P     : constant String := Next_Reg (Ctx.E, "aabtp");
                     Is_Abt    : constant String := Next_Reg (Ctx.E, "aisabt");
                     Trig_Hit  : Unbounded_String;
                     Hit_B     : constant String := Next_Reg (Ctx.E, "ahit");
                     Base_D    : constant Natural := Cleanup_Depth (Ctx);
                  begin
                     Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (L_Pad),
                         Current_Exn   => Null_Unbounded_String,
                         In_Handler    => False,
                         Cleanup_Depth => Base_D));
                     Emit_Stmt_List (Ctx, Abort_P.L1);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & L_Done);
                     end if;
                     Handler_Vecs.Delete_Last (Ctx.Handlers);

                     -- Normal completion of abortable part: leave ATC and run trigger if it fired
                     -- (Nounwind => False so any exception from triggering entry call propagates!)
                     Emit_Label (Ctx.E, L_Done);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_atc_leave", Atc_Ptr, "i32", Trig_Hit, Nounwind => False);
                     Emit_Inst (Ctx.E, Hit_B & " = cmp_ne.i32 " & To_String (Trig_Hit) & ", 0");
                     Emit_Term (Ctx.E, "br " & Hit_B & ", " & L_Trig_Post & ", " & L_End);

                     -- Landing pad: distinguish @__ada_exc_abort from normal user exceptions
                     Emit_Label (Ctx.E, L_Pad, Atc_Exn & ": ptr");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_occ_id", Atc_Exn, "ptr", Exc_Id, Nounwind => True);
                     Emit_Inst (Ctx.E, Abt_P & " = addr @__ada_exc_abort");
                     Emit_Inst (Ctx.E, Is_Abt & " = cmp_eq.ptr " & To_String (Exc_Id) & ", " & Abt_P);
                     Emit_Term (Ctx.E, "br " & Is_Abt & ", " & L_Aborted & ", " & L_Other);

                     -- Caught @__ada_exc_abort: finalize THIS ATC frame. Only branch to
                     -- L_Trig_Post when THIS ATC's trigger fired (RM 9.7.4(6-8), 9.8(15-19));
                     -- otherwise re-raise Atc_Exn for outer ATC or external task abort!
                     Emit_Label (Ctx.E, L_Aborted);
                     Emit_Unwind_To (Ctx, Base_D);
                     declare
                        Abt_Hit  : Unbounded_String;
                        Abt_HitB : constant String := Next_Reg (Ctx.E, "aahit");
                        L_Chk    : constant String := Next_Label (Ctx.E, "atc_chk");
                        L_Reabt  : constant String := Next_Label (Ctx.E, "atc_reab");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_atc_leave", Atc_Ptr, "i32", Abt_Hit, Nounwind => False);
                        Emit_Inst (Ctx.E, Abt_HitB & " = cmp_ne.i32 " & To_String (Abt_Hit) & ", 0");
                        Emit_Term (Ctx.E, "br " & Abt_HitB & ", " & L_Chk & ", " & L_Reabt);
                        Emit_Label (Ctx.E, L_Chk);
                        -- RM 9.8(15): Check for any concurrent external abort before running trigger body
                        Emit_Call_Or_Invoke (Ctx, "@__ada_atc_check", "", Nounwind => False);
                        Emit_Term (Ctx.E, "jmp " & L_Trig_Post);
                        Emit_Label (Ctx.E, L_Reabt);
                        Emit_Raise_Occurrence (Ctx, Atc_Exn);
                     end;

                     -- Other exception escaped: cancel ATC frame without propagating trigger exc and re-raise
                     Emit_Label (Ctx.E, L_Other);
                     Emit_Unwind_To (Ctx, Base_D);
                     Emit_Call_Or_Invoke (Ctx, "@__ada_atc_cancel", Atc_Ptr, Nounwind => True);
                     Emit_Raise_Occurrence (Ctx, Atc_Exn);
                  end Emit_ATC_Abortable_Body;

                  L_Trig  : constant String := Next_Label (Ctx.E, "atc_trig");
                  L_Abt   : constant String := Next_Label (Ctx.E, "atc_abt");
                  L_End   : constant String := Next_Label (Ctx.E, "atc_end");
               begin
                  if Node_Valid (Trig_S)
                    and then (Get_Node (Trig_S).Stmt_Kind = A_Delay_Relative_Statement
                              or else Get_Node (Trig_S).Stmt_Kind = A_Delay_Until_Statement)
                  then
                     -- Delay triggering alternative (RM 9.7.4)
                     declare
                        Rem_Ns  : Unbounded_String;
                        Exp_C   : constant String := Next_Reg (Ctx.E, "atc_exp");
                        Atc_Ptr : Unbounded_String;
                     begin
                        if Get_Node (Trig_S).Stmt_Kind = A_Delay_Relative_Statement then
                           Rem_Ns := To_Unbounded_String (Emit_Duration_Ns (Ctx, Get_Node (Trig_S).C1));
                        else
                           Rem_Ns := To_Unbounded_String (Emit_Delay_Until_Rel_Ns (Ctx, Get_Node (Trig_S).C1));
                        end if;
                        Emit_Inst (Ctx.E, Exp_C & " = cmp_le_s.i64 " & To_String (Rem_Ns) & ", 0");
                        Emit_Term (Ctx.E, "br " & Exp_C & ", " & L_Trig & ", " & L_Abt);

                        Emit_Label (Ctx.E, L_Abt);
                        Emit_Call_Or_Invoke (Ctx, "@__ada_atc_delay_enter", To_String (Rem_Ns), "ptr", Atc_Ptr, Nounwind => True);
                        Emit_ATC_Abortable_Body (To_String (Atc_Ptr), L_Trig, L_End);

                        Emit_Label (Ctx.E, L_Trig);
                        Emit_Rest_Of_Stmts (Ctx, Trig_P.L1, Trig_S);
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "jmp " & L_End);
                        end if;

                        Emit_Label (Ctx.E, L_End);
                     end;
                  elsif Node_Valid (Trig_S) then
                     -- Entry call triggering alternative (RM 9.7.4(6), 9.5.4(10-11)):
                     -- pack args once and invoke @__ada_atc_entry_enter directly (returns null
                     -- if the entry completed synchronously, skipping the abortable part!).
                     declare
                        TRec       : constant Node_Rec := Get_Node (Trig_S);
                        Target_Ptr : Unbounded_String;
                        EI         : Entry_CG_Info;
                        Found_EI   : Boolean := False;
                        Idx_I32    : Unbounded_String;
                        Copybacks  : Out_Copyback_Vecs.Vector;
                        Pkt_R      : Unbounded_String := To_Unbounded_String ("null");
                        Entry_Decl : Node_Id := Nil_Node_Id;
                        Tgt_Kind   : Unbounded_String;
                        Tgt_Handle : Unbounded_String;
                        Is_Sync    : constant String := Next_Reg (Ctx.E, "atc_sy");
                        Atc_Ptr    : Unbounded_String;
                     begin
                        Resolve_Entry_Call_Target (Ctx, Trig_S, Target_Ptr, EI, Found_EI, Idx_I32, Entry_Decl);
                        if Found_EI and then Length (Target_Ptr) > 0 then
                           if Node_Valid (Entry_Decl) and then EI.Has_Params then
                              Pack_Entry_Args (Ctx, Entry_Decl, To_String (EI.Pkt_Type), TRec.L1, Copybacks, Pkt_R);
                           end if;

                           if EI.Is_Protected then
                              declare
                                 Hdr : constant String := Next_Reg (Ctx.E, "atchdr");
                              begin
                                 Emit_Inst (Ctx.E, Hdr & " = load.ptr " & To_String (Target_Ptr) & ", align 8");
                                 Tgt_Kind   := To_Unbounded_String ("1");
                                 Tgt_Handle := To_Unbounded_String (Hdr);
                              end;
                           else
                              Tgt_Kind   := To_Unbounded_String ("0");
                              Tgt_Handle := Target_Ptr;
                           end if;

                           Emit_Call_Or_Invoke (Ctx, "@__ada_atc_entry_enter",
                             To_String (Tgt_Kind) & ", " & To_String (Tgt_Handle) & ", "
                             & To_String (Idx_I32) & ", " & To_String (Pkt_R),
                             "ptr", Atc_Ptr, Nounwind => False);
                           Emit_Inst (Ctx.E, Is_Sync & " = cmp_eq.ptr " & To_String (Atc_Ptr) & ", null");
                           Emit_Term (Ctx.E, "br " & Is_Sync & ", " & L_Trig & ", " & L_Abt);

                           Emit_Label (Ctx.E, L_Abt);
                           Emit_ATC_Abortable_Body (To_String (Atc_Ptr), L_Trig, L_End);

                           Emit_Label (Ctx.E, L_Trig);
                           Emit_Copybacks (Ctx, Copybacks);
                           Emit_Rest_Of_Stmts (Ctx, Trig_P.L1, Trig_S);
                           if not Is_Terminated (Ctx.E) then
                              Emit_Term (Ctx.E, "jmp " & L_End);
                           end if;

                           Emit_Label (Ctx.E, L_End);
                        else
                           Emit_Stmt_List (Ctx, Abort_P.L1);
                        end if;
                     end;
                  end if;
               end;
            end if;

         when others =>
            null;
      end case;
   end Emit_Select_Stmt;

   procedure Emit_Requeue_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec       : constant Node_Rec := Get_Node (Stmt);
      Target_Ptr : Unbounded_String;
      EI         : Entry_CG_Info;
      Found_EI   : Boolean := False;
      Idx_I32    : Unbounded_String;
      With_Abort : constant String :=
        A95_Containers.Sel_Str (SRec.Stmt_Kind = A_Requeue_Statement_With_Abort or else SRec.Is_With_Abort, "1", "0");
      Tgt_Kind   : Unbounded_String;
      Tgt_Handle : Unbounded_String;
      Entry_Decl : Node_Id := Nil_Node_Id;
      pragma Warnings (Off, Entry_Decl);
   begin
      Resolve_Entry_Call_Target (Ctx, Stmt, Target_Ptr, EI, Found_EI, Idx_I32, Entry_Decl);
      if not Found_EI or else Length (Target_Ptr) = 0 then
         return;
      end if;

      if EI.Is_Protected then
         declare
            Hdr : constant String := Next_Reg (Ctx.E, "rqhdr");
         begin
            Emit_Inst (Ctx.E, Hdr & " = load.ptr " & To_String (Target_Ptr) & ", align 8");
            Tgt_Kind   := To_Unbounded_String ("1");
            Tgt_Handle := To_Unbounded_String (Hdr);
         end;
      else
         Tgt_Kind   := To_Unbounded_String ("0");
         Tgt_Handle := Target_Ptr;
      end if;

      if not Accept_Ctx_Vecs.Is_Empty (Accept_Ctx_Stack) then
         -- Task `requeue` inside an `accept` body (RM 9.5.4)
         declare
            AC : constant Accept_Ctx_Rec := Accept_Ctx_Vecs.Last_Element (Accept_Ctx_Stack);
         begin
            Emit_Unwind_To (Ctx, AC.Cleanup_Depth);
            Emit_Call_Or_Invoke (Ctx, "@__ada_accept_end_requeue",
              To_String (AC.Self_Reg) & ", " & To_String (AC.Call_Reg) & ", "
              & To_String (Tgt_Kind) & ", " & To_String (Tgt_Handle) & ", "
              & To_String (Idx_I32) & ", " & With_Abort,
              Nounwind => True);
            Emit_Term (Ctx.E, "jmp " & To_String (AC.Exit_Lbl));
         end;
      else
         -- Protected entry body `requeue` (to protected OR task entry!)
         Emit_Unwind_To (Ctx, 0);
         Emit_Call_Or_Invoke (Ctx, "@__ada_prot_requeue_ex",
           To_String (Tgt_Kind) & ", " & To_String (Tgt_Handle) & ", "
           & To_String (Idx_I32) & ", " & With_Abort,
           Nounwind => True);
         Emit_Term (Ctx.E, "ret 0");
      end if;
   end Emit_Requeue_Stmt;

   procedure Emit_Delay_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec : constant Node_Rec := Get_Node (Stmt);
   begin
      if SRec.Stmt_Kind = A_Delay_Relative_Statement then
         declare
            Ns : constant String := Emit_Duration_Ns (Ctx, SRec.C1);
         begin
            Emit_Call_Or_Invoke (Ctx, "@__ada_delay_rel", Ns, Nounwind => False);
         end;
      elsif SRec.Stmt_Kind = A_Delay_Until_Statement then
         declare
            TV      : constant Expr_Val := Emit_Expr (Ctx, SRec.C1);
            T64     : constant String := Emit_Widen_To_I64 (Ctx, To_String (TV.Reg), To_String (TV.Pir_Type), False);
            Is_Mono : constant Boolean := Is_Monotonic_Time_Type (TV.Ada_Type);
         begin
            if Is_Mono then
               Emit_Call_Or_Invoke (Ctx, "@__ada_delay_until_mono", T64, Nounwind => False);
            else
               Emit_Call_Or_Invoke (Ctx, "@__ada_delay_until_wall", T64, Nounwind => False);
            end if;
         end;
      end if;
   end Emit_Delay_Stmt;

   procedure Emit_Abort_Stmt (Ctx : A95_CG_State.Context; Stmt : Node_Id) is
      SRec : constant Node_Rec := Get_Node (Stmt);
   begin
      for I in 1 .. List_Length (SRec.L1) loop
         declare
            TN : constant Node_Id := List_Item (SRec.L1, I);
            TH : constant String := Emit_Task_Handle_Expr (Ctx, TN);
         begin
            if TH'Length > 0 then
               -- RM 9.8(15-19): aborting Self (or a task in an abortable region) may unwind!
               Emit_Call_Or_Invoke (Ctx, "@__ada_task_abort", TH, Nounwind => False);
            end if;
         end;
      end loop;
   end Emit_Abort_Stmt;

end A95_CG_Stmt.Conc;
