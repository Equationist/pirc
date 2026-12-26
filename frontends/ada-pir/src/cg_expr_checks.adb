-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with DIANA; use DIANA;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;
with Cg_Expr_Arrays;
with Cg_Expr_Composite;
with Cg_Expr_Scalar;

package body Cg_Expr_Checks is

   procedure Emit_Check_F64_Fits_F32
     (Ctx     : Context;
      F64_Reg : String)
   is
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      declare
         FMax : constant String := Emit_Float_Const_Safe (Ctx, F32_Max_Val, "f64", "f32mx");
         FMin : constant String := Emit_Float_Const_Safe (Ctx, -F32_Max_Val, "f64", "f32mn");
         GtMx : constant String := Next_Reg (Ctx.E, "f32gt");
         LtMn : constant String := Next_Reg (Ctx.E, "f32lt");
         Ovf  : constant String := Next_Reg (Ctx.E, "f32ov");
      begin
         Emit_Inst (Ctx.E, GtMx & " = fcmp_ugt.f64 " & F64_Reg & ", " & FMax);
         Emit_Inst (Ctx.E, LtMn & " = fcmp_ult.f64 " & F64_Reg & ", " & FMin);
         Emit_Inst (Ctx.E, Ovf & " = or.i8 " & GtMx & ", " & LtMn);
         Emit_Check_Fail_If (Ctx, Ovf);
      end;
   end Emit_Check_F64_Fits_F32;

   function Emit_Local_Or_Captured_Ptr
     (Ctx        : Context;
      Owner_Subp : Unsigned_32;
      Local_Reg  : Unbounded_String;
      Cap_Slot   : Natural;
      Prefix     : String := "lcp") return String
   is
   begin
      if Owner_Subp = Ctx.Cur_Subp_Key and then Length (Local_Reg) > 0 then
         return To_String (Local_Reg);
      elsif Cap_Slot > 0 and then Owner_Subp /= 0 then
         declare
            SP : constant String := Emit_Captured_Slot_Ptr (Ctx, Owner_Subp, Cap_Slot);
         begin
            if SP /= "0" then
               declare
                  LP : constant String := Next_Reg (Ctx.E, Prefix);
               begin
                  Emit_Inst (Ctx.E, LP & " = load.ptr " & SP & ", align " & Al_Ptr (Ctx));
                  return LP;
               end;
            end if;
         end;
      end if;
      return "";
   end Emit_Local_Or_Captured_Ptr;

   procedure Emit_Check_Fail_If (Ctx : Context; Cond_Reg : String; Tag : String := "") is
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
     (Ctx    : Context;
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

   function Format_U64_Imm_For_Pir (Val : Unsigned_64) return String is
      Hex : constant String := "0123456789abcdef";
   begin
      if Val.Hi < 2_147_483_648 then
         return Img (To_I64 (Val));
      end if;
      declare
         Res : String (1 .. 18);
         H   : Unsigned_32 := Val.Hi;
         L   : Unsigned_32 := Val.Lo;
      begin
         Res (1) := '0';
         Res (2) := 'x';
         for P in reverse 11 .. 18 loop
            Res (P) := Hex (Integer (L mod 16) + 1);
            L := L / 16;
         end loop;
         for P in reverse 3 .. 10 loop
            Res (P) := Hex (Integer (H mod 16) + 1);
            H := H / 16;
         end loop;
         return Res;
      end;
   end Format_U64_Imm_For_Pir;

   procedure Parse_Static_I64 (S : String; Ok : out Boolean; Val : out Integer_64) is
      Neg : Boolean := False;
      Idx : Integer := S'First;
      Acc : Integer_64 := 0;
      Dig : Integer_64;
   begin
      Ok  := False;
      Val := 0;
      if S'Length = 0 then
         return;
      end if;
      if S = "-9223372036854775808" then
         Ok  := True;
         Val := Integer_64'First;
         return;
      end if;
      if S (Idx) = '-' then
         Neg := True;
         Idx := Idx + 1;
         if Idx > S'Last then
            return;
         end if;
      end if;
      for K in Idx .. S'Last loop
         if S (K) < '0' or else S (K) > '9' then
            return;
         end if;
         Dig := Integer_64 (Character'Pos (S (K)) - Character'Pos ('0'));
         if Acc > (Integer_64'Last - Dig) / 10 then
            return;
         end if;
         Acc := Acc * 10 + Dig;
      end loop;
      if Neg then
         Val := -Acc;
      else
         Val := Acc;
      end if;
      Ok := True;
   end Parse_Static_I64;

   procedure Emit_I64_Bounds_Check
     (Ctx   : Context;
      V64   : String;
      Lo_64 : String;
      Hi_64 : String;
      Tag   : String := "")
   is
      Lo_Ok, Hi_Ok : Boolean;
      Lo_V, Hi_V   : Integer_64;
   begin
      Parse_Static_I64 (Lo_64, Lo_Ok, Lo_V);
      Parse_Static_I64 (Hi_64, Hi_Ok, Hi_V);
      if Lo_Ok and then Hi_Ok then
         if Lo_V = Integer_64'First and then Hi_V = Integer_64'Last then
            return;
         elsif Lo_V > Hi_V then
            declare
               Always_Bad : constant String := Next_Reg (Ctx.E, "bfail");
            begin
               Emit_Inst (Ctx.E, Always_Bad & " = const.i8 1");
               Emit_Check_Fail_If (Ctx, Always_Bad, Tag => Tag);
            end;
            return;
         elsif Lo_V = Integer_64'First then
            declare
               C2 : constant String := Next_Reg (Ctx.E, "bhi");
            begin
               Emit_Inst (Ctx.E, C2 & " = cmp_gt_s.i64 " & V64 & ", " & Hi_64);
               Emit_Check_Fail_If (Ctx, C2, Tag => Tag);
            end;
            return;
         elsif Hi_V = Integer_64'Last then
            declare
               C1 : constant String := Next_Reg (Ctx.E, "blo");
            begin
               Emit_Inst (Ctx.E, C1 & " = cmp_lt_s.i64 " & V64 & ", " & Lo_64);
               Emit_Check_Fail_If (Ctx, C1, Tag => Tag);
            end;
            return;
         else
            declare
               Span_U  : constant Unsigned_64 := U64_Mod (Hi_V) - U64_Mod (Lo_V);
               Off_Reg : Unbounded_String;
               Bad     : constant String := Next_Reg (Ctx.E, "bbad");
            begin
               if Lo_V = 0 then
                  Off_Reg := To_Unbounded_String (V64);
               else
                  declare
                     OReg : constant String := Next_Reg (Ctx.E, "boff");
                  begin
                     Emit_Inst (Ctx.E, OReg & " = sub.i64 " & V64 & ", " & Lo_64);
                     Off_Reg := To_Unbounded_String (OReg);
                  end;
               end if;
               Emit_Inst (Ctx.E, Bad & " = cmp_gt_u.i64 " & To_String (Off_Reg) & ", " & Format_U64_Imm_For_Pir (Span_U));
               Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
            end;
            return;
         end if;
      end if;
      declare
         Off_Reg  : Unbounded_String;
         Span_Reg : Unbounded_String;
         Empty    : constant String := Next_Reg (Ctx.E, "bemp");
         Oob      : constant String := Next_Reg (Ctx.E, "boob");
         Bad      : constant String := Next_Reg (Ctx.E, "bbad");
      begin
         if Lo_Ok and then Lo_V = 0 then
            Off_Reg  := To_Unbounded_String (V64);
            Span_Reg := To_Unbounded_String (Hi_64);
         else
            declare
               OReg : constant String := Next_Reg (Ctx.E, "boff");
               SReg : constant String := Next_Reg (Ctx.E, "bspn");
            begin
               Emit_Inst (Ctx.E, OReg & " = sub.i64 " & V64 & ", " & Lo_64);
               Emit_Inst (Ctx.E, SReg & " = sub.i64 " & Hi_64 & ", " & Lo_64);
               Off_Reg  := To_Unbounded_String (OReg);
               Span_Reg := To_Unbounded_String (SReg);
            end;
         end if;
         Emit_Inst (Ctx.E, Empty & " = cmp_gt_s.i64 " & Lo_64 & ", " & Hi_64);
         Emit_Inst (Ctx.E, Oob   & " = cmp_gt_u.i64 " & To_String (Off_Reg) & ", " & To_String (Span_Reg));
         Emit_Inst (Ctx.E, Bad   & " = or.i8 " & Empty & ", " & Oob);
         Emit_Check_Fail_If (Ctx, Bad, Tag => Tag);
      end;
   end Emit_I64_Bounds_Check;

   procedure Emit_Float_Bounds_Check
     (Ctx    : Context;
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

   procedure Try_Load_Saved_Expr
     (Ctx   : Context;
      Node  : TREE;
      Res   : out Expr_Val;
      Found : out Boolean)
   is
      NK      : Unsigned_32;
      Loc_Res : Expr_Val;
      Hit_K   : Unsigned_32 := 0;
      Has_Hit : Boolean := False;
   begin
      Found := False;
      Res   := Loc_Res;
      if Is_Void_Tree (Node) then
         return;
      end if;
      NK := Tree_Key (Node);
      if Ctx.Cur_Comp_Key /= 0 then
         declare
            CK_Sfx : constant String := "_c_" & Img (Long_Integer (Ctx.Cur_Comp_Key));
            KT     : constant Unsigned_32 := Inst_Tagged_Key (NK, To_String (Ctx.Gen_Inst_Tag) & CK_Sfx);
            KR     : constant Unsigned_32 := Inst_Tagged_Key (NK, CK_Sfx);
         begin
            if Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, KT) then
               Hit_K   := KT;
               Has_Hit := True;
            elsif KT /= KR and then Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, KR) then
               Hit_K   := KR;
               Has_Hit := True;
            end if;
         end;
      end if;
      if not Has_Hit then
         if not Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, NK) then
            return;
         end if;
         Hit_K := NK;
      end if;
      declare
         SE : constant Saved_Expr_Info := Saved_Expr_Maps.Element (Ctx.Saved_Expr_Vals, Hit_K);
      begin
         if SE.Is_Global or else SE.Owner_Subp = Ctx.Cur_Subp_Key then
            Loc_Res.Kind     := EK_Scalar;
            Loc_Res.Reg      := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (SE.Ptr_Reg), To_String (SE.Pir_Type), SE.Align, SE.Is_Global));
            Loc_Res.Pir_Type := SE.Pir_Type;
            Loc_Res.Ada_Type := SE.Ada_Type;
            Loc_Res.Align    := SE.Align;
            Res   := Loc_Res;
            Found := True;
            return;
         elsif SE.Cap_Slot > 0 and then SE.Owner_Subp /= 0 then
            declare
               UP : constant String := Emit_Captured_Slot_Ptr (Ctx, SE.Owner_Subp, SE.Cap_Slot);
            begin
               if UP /= "0" then
                  declare
                     LP : constant String := Next_Reg (Ctx.E, "ssup");
                     LV : constant String := Next_Reg (Ctx.E, "ssul");
                  begin
                     Emit_Inst (Ctx.E, LP & " = load.ptr " & UP & ", align " & Al_Ptr (Ctx));
                     Emit_Inst (Ctx.E, LV & " = load." & To_String (SE.Pir_Type) & " " & LP & ", align " & Img (Max_Nat (1, Min_Nat (SE.Align, Target_Align_For_Type (Ctx, To_String (SE.Pir_Type))))));
                     Loc_Res.Kind     := EK_Scalar;
                     Loc_Res.Reg      := To_Unbounded_String (LV);
                     Loc_Res.Pir_Type := SE.Pir_Type;
                     Loc_Res.Ada_Type := SE.Ada_Type;
                     Loc_Res.Align    := SE.Align;
                     Res   := Loc_Res;
                     Found := True;
                     return;
                  end;
               end if;
            end;
         end if;
      end;
   end Try_Load_Saved_Expr;

   -- Helper: load a pre-evaluated scalar from a saved global or hoisted entry alloca
   function Load_Saved_Slot
     (Ctx     : Context;
      Ptr_Str : String;
      Pir_Ty  : String;
      Align   : Natural;
      Is_Glob : Boolean) return String
   is
      V  : constant String := Next_Reg (Ctx.E, "svl");
      Al : constant Natural := Max_Nat (1, Min_Nat (Align, Target_Align_For_Type (Ctx, Pir_Ty)));
   begin
      if Is_Glob then
         declare
            A : constant String := Next_Reg (Ctx.E, "sva");
         begin
            Emit_Inst (Ctx.E, A & " = addr " & Ptr_Str);
            Emit_Inst (Ctx.E, V & " = load." & Pir_Ty & " " & A & ", align " & Img (Al));
         end;
      else
         Emit_Inst (Ctx.E, V & " = load." & Pir_Ty & " " & Ptr_Str & ", align " & Img (Al));
      end if;
      return V;
   end Load_Saved_Slot;

   procedure Save_Scalar_Slot
     (Ctx         : Context;
      Val_Reg     : String;
      Pir_Ty      : String;
      Align       : Natural;
      Ptr_Out     : out Unbounded_String;
      Is_Glob_Out : out Boolean)
   is
      Al : constant Natural := Max_Nat (1, Min_Nat (Align, Target_Align_For_Type (Ctx, Pir_Ty)));
   begin
      if Ctx.Cur_Subp_Key = 0 then
         declare
            GSym : constant String := "@ada_sv_" & Img (Next_Sym_Id (Ctx.E));
            A    : constant String := Next_Reg (Ctx.E, "sva");
         begin
            Add_Global_Decl (Ctx.E, GSym, Format_Data_Zero ("", GSym, Pir_Ty, Al));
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
            Reg : TREE := CONST_VOID;
         begin
            if KIND (Cur) in CLASS_DEF_NAME then
               Reg := D (XD_REGION, Cur);
            end if;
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
      SN : TREE := CONST_VOID;
   begin
      if not Is_Void_Tree (TS) then
         SN := D (XD_SOURCE_NAME, TS);
      end if;
      return not Is_Void_Tree (SN) and then KIND (SN) in CLASS_TYPE_NAME
        and then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, SN)) = TS;
   end Is_Named_Subtype_Node;

   function Has_Dynamic_Scalar_Range (T : TREE) return Boolean is
      Rng : TREE;
   begin
      if Is_Void_Tree (T) or else (KIND (T) /= DN_INTEGER and then KIND (T) /= DN_ENUMERATION and then KIND (T) /= DN_FLOAT and then KIND (T) /= DN_FIXED) then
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

   procedure Emit_Store_Range_Pair
     (Ctx      : Context;
      Base_Ptr : String;
      Lo_Reg   : String;
      Hi_Reg   : String;
      Pir_Ty   : String;
      Align    : Natural;
      Prefix   : String := "srp")
   is
      P0 : constant String := Next_Reg (Ctx.E, Prefix & "0");
      P1 : constant String := Next_Reg (Ctx.E, Prefix & "1");
   begin
      Emit_Inst (Ctx.E, P0 & " = elem_ptr " & Pir_Ty & ", " & Base_Ptr & ", 0");
      Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Lo_Reg & ", " & P0 & ", align " & Img (Align));
      Emit_Inst (Ctx.E, P1 & " = elem_ptr " & Pir_Ty & ", " & Base_Ptr & ", 1");
      Emit_Inst (Ctx.E, "store." & Pir_Ty & " " & Hi_Reg & ", " & P1 & ", align " & Img (Align));
   end Emit_Store_Range_Pair;

   function Find_Frame_Cap_Slot
     (Ctx        : Context;
      Cap_K      : Unsigned_32;
      Fallback_K : Unsigned_32 := 0) return Natural
   is
      Use_K : Unsigned_32 := Cap_K;
   begin
      if Ctx.Cur_Subp_Key = 0 or else Length (Ctx.Cur_Frame_Reg) = 0
        or else not Subp_Maps.Contains (Ctx.Subps, Ctx.Cur_Subp_Key)
      then
         return 0;
      end if;
      if not Var_Maps.Contains (Ctx.Vars, Use_K) and then Fallback_K /= 0 and then Var_Maps.Contains (Ctx.Vars, Fallback_K) then
         Use_K := Fallback_K;
      end if;
      if Var_Maps.Contains (Ctx.Vars, Use_K)
        and then Var_Maps.Element (Ctx.Vars, Use_K).Owner_Subp = Ctx.Cur_Subp_Key
      then
         return Var_Maps.Element (Ctx.Vars, Use_K).Captured_Slot;
      end if;
      return 0;
   end Find_Frame_Cap_Slot;

   procedure Emit_Capture_To_Frame_Slot
     (Ctx      : Context;
      Cap_Slot : Natural;
      Val_Ptr  : String;
      Prefix   : String := "cf")
   is
      SI_F : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Ctx.Cur_Subp_Key);
      FP_S : constant String := Next_Reg (Ctx.E, Prefix);
   begin
      Emit_Inst (Ctx.E, FP_S & " = field_ptr " & To_String (SI_F.Frame_Type) & ", " & To_String (Ctx.Cur_Frame_Reg) & ", " & Img (Cap_Slot));
      Emit_Inst (Ctx.E, "store.ptr " & Val_Ptr & ", " & FP_S & ", align " & Al_Ptr (Ctx));
   end Emit_Capture_To_Frame_Slot;

   procedure Emit_Load_Range_Pair
     (Ctx      : Context;
      Base_Ptr : String;
      Pir_Ty   : String;
      Align    : Natural;
      Prefix   : String;
      Lo_Out   : out Unbounded_String;
      Hi_Out   : out Unbounded_String)
   is
      P0 : constant String := Next_Reg (Ctx.E, Prefix & "0");
      P1 : constant String := Next_Reg (Ctx.E, Prefix & "1");
      V0 : constant String := Next_Reg (Ctx.E, Prefix & "l");
      V1 : constant String := Next_Reg (Ctx.E, Prefix & "h");
   begin
      Emit_Inst (Ctx.E, P0 & " = elem_ptr " & Pir_Ty & ", " & Base_Ptr & ", 0");
      Emit_Inst (Ctx.E, V0 & " = load." & Pir_Ty & " " & P0 & ", align " & Img (Align));
      Emit_Inst (Ctx.E, P1 & " = elem_ptr " & Pir_Ty & ", " & Base_Ptr & ", 1");
      Emit_Inst (Ctx.E, V1 & " = load." & Pir_Ty & " " & P1 & ", align " & Img (Align));
      Lo_Out := To_Unbounded_String (V0);
      Hi_Out := To_Unbounded_String (V1);
   end Emit_Load_Range_Pair;

   function Count_Record_Discs (Ctx : Context; Rec_T : TREE) return Natural is
      BT : constant TREE := Subst_Base_Type (Ctx, Rec_T);
      DS : constant TREE := Rec_Disc_S (BT);
      N  : Natural := 0;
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
                        N := N + 1;
                     end loop;
                  end;
               end if;
            end loop;
         end;
      end if;
      return N;
   end Count_Record_Discs;

   procedure Collect_Record_Disc_Types
     (Ctx   : Context;
      Rec_T : TREE;
      DTs   : out Tree_Vecs.Vector)
   is
      BT : constant TREE := Subst_Base_Type (Ctx, Rec_T);
      DS : constant TREE := Rec_Disc_S (BT);
      V  : Tree_Vecs.Vector;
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
                        Tree_Vecs.Append (V, Subst_Tree (Ctx, D (SM_OBJ_TYPE, ID)));
                     end loop;
                  end;
               end if;
            end loop;
         end;
      end if;
      DTs := V;
   end Collect_Record_Disc_Types;

   procedure Store_Saved_Type_Range
     (Ctx      : Context;
      Type_Key : Unsigned_32;
      SR       : Saved_Range_Info)
   is
      Tag      : constant String := To_String (Ctx.Gen_Inst_Tag);
      Tagged_K : constant Unsigned_32 := Inst_Tagged_Key (Type_Key, Tag);
   begin
      Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, Tagged_K, SR);
      if Tagged_K /= Type_Key and then not Ctx.In_Gen_Body then
         Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, Type_Key, SR);
      end if;
   end Store_Saved_Type_Range;

   procedure Store_Saved_Type_Disc
     (Ctx      : Context;
      Type_Key : Unsigned_32;
      SD       : Saved_Disc_Info)
   is
      Tag      : constant String := To_String (Ctx.Gen_Inst_Tag);
      Tagged_K : constant Unsigned_32 := Inst_Tagged_Key (Type_Key, Tag);
   begin
      Saved_Disc_Maps.Include (Ctx.Saved_Type_Discs, Tagged_K, SD);
      if Tagged_K /= Type_Key and then not Ctx.In_Gen_Body then
         Saved_Disc_Maps.Include (Ctx.Saved_Type_Discs, Type_Key, SD);
      end if;
   end Store_Saved_Type_Disc;

   procedure Exclude_Type_Constraints
     (Ctx       : Context;
      T         : TREE;
      Anon_Only : Boolean := False)
   is
      Tag : constant String := To_String (Ctx.Gen_Inst_Tag);

      procedure Excl_Key (K : Unsigned_32) is
         TK : constant Unsigned_32 := Inst_Tagged_Key (K, Tag);
      begin
         Saved_Range_Maps.Exclude (Ctx.Saved_Type_Ranges, TK);
         Saved_Disc_Maps.Exclude (Ctx.Saved_Type_Discs, TK);
         if TK /= K and then not Ctx.In_Gen_Body then
            Saved_Range_Maps.Exclude (Ctx.Saved_Type_Ranges, K);
            Saved_Disc_Maps.Exclude (Ctx.Saved_Type_Discs, K);
         end if;
      end Excl_Key;
   begin
      if Is_Void_Tree (T) then
         return;
      end if;
      Excl_Key (Tree_Key (T));
      if KIND (T) = DN_CONSTRAINED_ARRAY then
         declare
            ATI : constant Type_Info := Get_Type_Info (Ctx, T);
         begin
            for D_I in 1 .. Min_Int (ATI.NDims, Max_Array_Dims) loop
               if not Is_Void_Tree (ATI.Dims (D_I).Idx_Type) then
                  declare
                     IT_O : constant TREE := Subst_Resolve_Type (Ctx, ATI.Dims (D_I).Idx_Type);
                  begin
                     if not Is_Void_Tree (IT_O)
                       and then (not Anon_Only or else not Is_Named_Subtype_Node (Ctx, IT_O))
                     then
                        Excl_Key (Tree_Key (IT_O));
                     end if;
                  end;
               end if;
            end loop;
         end;
      elsif KIND (T) = DN_CONSTRAINED_ACCESS then
         declare
            DT_O : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, T));
         begin
            if not Is_Void_Tree (DT_O) then
               Exclude_Type_Constraints (Ctx, DT_O, Anon_Only => Anon_Only);
            end if;
         end;
      end if;
   end Exclude_Type_Constraints;

   procedure Propagate_Saved_Constraints
     (Ctx      : Context;
      Dst_T    : TREE;
      Src_T    : TREE;
      Did_Copy : in out Boolean)
   is
      Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
      DK, SK : Unsigned_32;

      function Find_Rng_Key (T : TREE) return Unsigned_32 is
         RK : constant Unsigned_32 := Tree_Key (T);
         TK : constant Unsigned_32 := Inst_Tagged_Key (RK, Tag);
      begin
         if TK /= RK and then Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, TK) then
            return TK;
         elsif Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, RK) then
            return RK;
         end if;
         return 0;
      end Find_Rng_Key;

      function Find_Disc_Key (T : TREE) return Unsigned_32 is
         RK : constant Unsigned_32 := Tree_Key (T);
         TK : constant Unsigned_32 := Inst_Tagged_Key (RK, Tag);
      begin
         if TK /= RK and then Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, TK) then
            return TK;
         elsif Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, RK) then
            return RK;
         end if;
         return 0;
      end Find_Disc_Key;
   begin
      if Is_Void_Tree (Dst_T) or else Is_Void_Tree (Src_T) or else Dst_T = Src_T then
         return;
      end if;
      DK := Find_Rng_Key (Dst_T);
      SK := Find_Rng_Key (Src_T);
      if DK = 0 and then SK /= 0 then
         Store_Saved_Type_Range (Ctx, Tree_Key (Dst_T), Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, SK));
         Did_Copy := True;
      end if;
      DK := Find_Disc_Key (Dst_T);
      SK := Find_Disc_Key (Src_T);
      if DK = 0 and then SK /= 0 then
         Store_Saved_Type_Disc (Ctx, Tree_Key (Dst_T), Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, SK));
         Did_Copy := True;
      end if;
      if KIND (Dst_T) = DN_CONSTRAINED_ARRAY and then KIND (Src_T) = DN_CONSTRAINED_ARRAY then
         declare
            DTI_C : constant Type_Info := Get_Type_Info (Ctx, Dst_T);
            STI_C : constant Type_Info := Get_Type_Info (Ctx, Src_T);
            ND_C  : constant Natural := Min_Int (DTI_C.NDims, STI_C.NDims);
         begin
            for D_I in 1 .. ND_C loop
               if not Is_Void_Tree (DTI_C.Dims (D_I).Idx_Type)
                 and then not Is_Void_Tree (STI_C.Dims (D_I).Idx_Type)
               then
                  declare
                     DI_T : constant TREE := Subst_Resolve_Type (Ctx, DTI_C.Dims (D_I).Idx_Type);
                     SI_T : constant TREE := Subst_Resolve_Type (Ctx, STI_C.Dims (D_I).Idx_Type);
                  begin
                     if not Is_Void_Tree (DI_T) and then not Is_Void_Tree (SI_T) then
                        DK := Find_Rng_Key (DI_T);
                        SK := Find_Rng_Key (SI_T);
                        if DK = 0 and then SK /= 0 then
                           Store_Saved_Type_Range (Ctx, Tree_Key (DI_T), Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, SK));
                           Did_Copy := True;
                        end if;
                     end if;
                  end;
               end if;
            end loop;
         end;
      elsif KIND (Dst_T) = DN_CONSTRAINED_ACCESS and then KIND (Src_T) = DN_CONSTRAINED_ACCESS then
         Propagate_Saved_Constraints
           (Ctx,
            Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Dst_T)),
            Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, Src_T)),
            Did_Copy);
      end if;
   end Propagate_Saved_Constraints;

   procedure Emit_Store_Disc_Array
     (Ctx      : Context;
      Base_Ptr : String;
      SD       : Saved_Disc_Info;
      Disc_Ts  : Tree_Vecs.Vector;
      Is_Glob  : Boolean;
      Prefix   : String := "sde")
   is
   begin
      for I in 1 .. SD.Count loop
         declare
            PT_I : constant String := To_String (Str_Vecs.Element (SD.Pir_Types, I - 1));
            LV_I : constant String := Load_Saved_Slot (Ctx, To_String (Str_Vecs.Element (SD.Ptrs, I - 1)), PT_I, Nat_Vecs.Element (SD.Aligns, I - 1), Is_Glob);
            DT_I : TREE := CONST_VOID;
            W64  : Unbounded_String;
            EP_I : constant String := Next_Reg (Ctx.E, Prefix);
         begin
            if I - 1 < Tree_Vecs.Length (Disc_Ts) then
               DT_I := Tree_Vecs.Element (Disc_Ts, I - 1);
            end if;
            W64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, LV_I, PT_I, DT_I));
            Emit_Inst (Ctx.E, EP_I & " = elem_ptr i64, " & Base_Ptr & ", " & Img (I - 1));
            Emit_Inst (Ctx.E, "store.i64 " & To_String (W64) & ", " & EP_I & ", align " & Al_I64 (Ctx));
         end;
      end loop;
   end Emit_Store_Disc_Array;

   procedure Save_Type_Range_Entry
     (Ctx        : Context;
      Type_Key   : Unsigned_32;
      Lo_Reg     : String;
      Hi_Reg     : String;
      Pir_Ty     : String;
      Align      : Natural;
      Export_Sym : String := "")
   is
      Al       : constant Natural := Max_Nat (1, Align);
      SR       : Saved_Range_Info;
      Tagged_K : constant Unsigned_32 := Inst_Tagged_Key (Type_Key, To_String (Ctx.Gen_Inst_Tag));
      CS       : Natural;
   begin
      Save_Scalar_Slot (Ctx, Lo_Reg, Pir_Ty, Al, SR.Lo_Ptr, SR.Is_Global);
      Save_Scalar_Slot (Ctx, Hi_Reg, Pir_Ty, Al, SR.Hi_Ptr, SR.Is_Global);
      SR.Pir_Type   := To_Unbounded_String (Pir_Ty);
      SR.Align      := Al;
      SR.Owner_Subp := Ctx.Cur_Subp_Key;
      -- Export deterministic global array(2, Pir_Ty) for cross-CU library subtypes
      if SR.Is_Global and then Export_Sym'Length > 0 then
         declare
            GA : constant String := Next_Reg (Ctx.E, "srga");
         begin
            Add_Global_Decl (Ctx.E, Export_Sym,
              Format_Data_Zero ("export", Export_Sym, "array(2, " & Pir_Ty & ")", Al));
            Emit_Inst (Ctx.E, GA & " = addr " & Export_Sym);
            Emit_Store_Range_Pair (Ctx, GA, Lo_Reg, Hi_Reg, Pir_Ty, Al, "srg");
            SR.Ext_Pair_Sym := To_Unbounded_String (Export_Sym);
         end;
      end if;
      -- Capture local subtype bounds into enclosing subprogram's static-link frame (recursion & multi-inst safe!)
      if not SR.Is_Global then
         CS := Find_Frame_Cap_Slot (Ctx, Tagged_K, Type_Key);
      else
         CS := 0;
      end if;
      if CS > 0 then
         declare
            Pair : constant String := Next_Reg (Ctx.E, "srpr");
         begin
            Emit_Entry_Alloca (Ctx.E, Pair & " = alloca array(2, " & Pir_Ty & "), align " & Img (Al));
            Emit_Store_Range_Pair (Ctx, Pair, Lo_Reg, Hi_Reg, Pir_Ty, Al, "srp");
            Emit_Capture_To_Frame_Slot (Ctx, CS, Pair, "srcf");
            SR.Cap_Slot := CS;
         end;
      end if;
      Store_Saved_Type_Range (Ctx, Type_Key, SR);
   end Save_Type_Range_Entry;

   procedure Try_Lookup_Saved_Range
     (Ctx   : Context;
      T     : TREE;
      SR    : out Saved_Range_Info;
      Found : out Boolean)
   is
      Loc_SR : Saved_Range_Info;

      function Check_Raw_Key (K : Unsigned_32) return Boolean is
      begin
         if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, K) then
            declare
               Cand : constant Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, K);
            begin
               if Cand.Is_Global or else Cand.Owner_Subp = Ctx.Cur_Subp_Key
                 or else (Cand.Cap_Slot > 0 and then Cand.Owner_Subp /= 0)
               then
                  Loc_SR := Cand;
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
      Found := False;
      SR    := Loc_SR;
      if Is_Void_Tree (T) then
         return;
      end if;
      if Check_Key (Tree_Key (T)) then
         SR    := Loc_SR;
         Found := True;
         return;
      end if;
      declare
         RT : constant TREE := Subst_Resolve_Type (Ctx, T);
      begin
         if not Is_Void_Tree (RT) and then RT /= T and then Check_Key (Tree_Key (RT)) then
            SR    := Loc_SR;
            Found := True;
            return;
         end if;
      end;
   end Try_Lookup_Saved_Range;

   procedure Try_Load_Saved_Range
     (Ctx    : Context;
      T      : TREE;
      Pir_Ty : out Unbounded_String;
      Lo_Reg : out Unbounded_String;
      Hi_Reg : out Unbounded_String;
      Found  : out Boolean)
   is
      Loc_PT : Unbounded_String := Null_Unbounded_String;
      Loc_Lo : Unbounded_String := Null_Unbounded_String;
      Loc_Hi : Unbounded_String := Null_Unbounded_String;

      function Load_Ext_Pair (Sym : String; PT : String; Al : Natural) return Boolean is
         GA : constant String := Next_Reg (Ctx.E, "srxa");
      begin
         Add_Global_Decl (Ctx.E, Sym, Format_Extern_Data (Sym, "array(2, " & PT & ")", Al));
         Emit_Inst (Ctx.E, GA & " = addr " & Sym);
         Emit_Load_Range_Pair (Ctx, GA, PT, Al, "srx", Loc_Lo, Loc_Hi);
         Loc_PT := To_Unbounded_String (PT);
         return True;
      end Load_Ext_Pair;

      function Check_Raw_Key (K : Unsigned_32) return Boolean is
      begin
         if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, K) then
            declare
               Cand : constant Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, K);
               PT   : constant String := To_String (Cand.Pir_Type);
               Al   : constant Natural := Max_Nat (1, Cand.Align);
            begin
               if Length (Cand.Ext_Pair_Sym) > 0 then
                  return Load_Ext_Pair (To_String (Cand.Ext_Pair_Sym), PT, Al);
               elsif Cand.Is_Global or else Cand.Owner_Subp = Ctx.Cur_Subp_Key then
                  Loc_PT := Cand.Pir_Type;
                  Loc_Lo := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (Cand.Lo_Ptr), PT, Al, Cand.Is_Global));
                  Loc_Hi := To_Unbounded_String (Load_Saved_Slot (Ctx, To_String (Cand.Hi_Ptr), PT, Al, Cand.Is_Global));
                  return True;
               elsif Cand.Cap_Slot > 0 and then Cand.Owner_Subp /= 0 then
                  declare
                     FP : constant String := Emit_Captured_Slot_Ptr (Ctx, Cand.Owner_Subp, Cand.Cap_Slot);
                  begin
                     if FP /= "0" then
                        declare
                           Pair : constant String := Next_Reg (Ctx.E, "srlp");
                        begin
                           Emit_Inst (Ctx.E, Pair & " = load.ptr " & FP & ", align " & Al_Ptr (Ctx));
                           Emit_Load_Range_Pair (Ctx, Pair, PT, Al, "srl", Loc_Lo, Loc_Hi);
                           Loc_PT := Cand.Pir_Type;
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
      Found  := False;
      if Is_Void_Tree (T) then
         return;
      end if;
      if Check_Key (Tree_Key (T)) then
         Pir_Ty := Loc_PT;
         Lo_Reg := Loc_Lo;
         Hi_Reg := Loc_Hi;
         Found  := True;
         return;
      end if;
      declare
         RT : constant TREE := Subst_Resolve_Type (Ctx, T);
      begin
         if not Is_Void_Tree (RT) and then RT /= T and then Check_Key (Tree_Key (RT)) then
            Pir_Ty := Loc_PT;
            Lo_Reg := Loc_Lo;
            Hi_Reg := Loc_Hi;
            Found  := True;
            return;
         end if;
         -- Cross-CU fallback: external library dynamic subtype bounds exported as @ada_sr__...
         if not Is_Void_Tree (RT) and then not U32_Sets.Contains (Ctx.Elab_Active_Types, Tree_Key (RT)) then
            if U32_Str_Maps.Contains (Ctx.Ext_Type_Range_Syms, Tree_Key (RT)) then
               if Load_Ext_Pair (To_String (U32_Str_Maps.Element (Ctx.Ext_Type_Range_Syms, Tree_Key (RT))), "i64", 8) then
                  Pir_Ty := Loc_PT;
                  Lo_Reg := Loc_Lo;
                  Hi_Reg := Loc_Hi;
                  Found  := True;
                  return;
               end if;
            elsif Is_Named_Subtype_Node (Ctx, RT) and then Has_Dynamic_Scalar_Range (RT) then
               declare
                  SN : constant TREE := D (XD_SOURCE_NAME, RT);
               begin
                  if Is_Library_Level (SN) and then not Is_Predefined_Region_Name (SN) then
                     declare
                        TI   : constant Type_Info := Get_Type_Info (Ctx, RT);
                        Is_D : constant Boolean := KIND (RT) = DN_INTEGER or else KIND (RT) = DN_ENUMERATION;
                        PT   : constant String := Sel_Str (Is_D, "i64", To_String (TI.Pir_Type));
                        Al   : constant Natural := Natural (Sel_Int (Is_D, 8, Integer (Max_Nat (1, TI.Align))));
                     begin
                        if Load_Ext_Pair ("@ada_sr__" & Qualified_Ada_Name (SN), PT, Al) then
                           Pir_Ty := Loc_PT;
                           Lo_Reg := Loc_Lo;
                           Hi_Reg := Loc_Hi;
                           Found  := True;
                           return;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end if;
      end;
   end Try_Load_Saved_Range;

   procedure Try_Load_Saved_Disc_I64
     (Ctx       : Context;
      Rec_Type  : TREE;
      Disc_Idx  : Positive;
      Disc_Type : TREE;
      Out_Reg   : out Unbounded_String;
      Found     : out Boolean)
   is
      Loc_Out : Unbounded_String := Null_Unbounded_String;

      function Load_Ext_Disc (Sym : String) return Boolean is
         GA    : constant String := Next_Reg (Ctx.E, "sdxa");
         EP    : constant String := Next_Reg (Ctx.E, "sdxe");
         LV    : constant String := Next_Reg (Ctx.E, "sdxv");
         Arr_N : constant Natural := Max_Nat (8, Max_Nat (Disc_Idx, Count_Record_Discs (Ctx, Rec_Type)));
      begin
         Add_Global_Decl (Ctx.E, Sym, Format_Extern_Data (Sym, "array(" & Img (Arr_N) & ", i64)", Target_Scalar_Align (Ctx, 8)));
         Emit_Inst (Ctx.E, GA & " = addr " & Sym);
         Emit_Inst (Ctx.E, EP & " = elem_ptr i64, " & GA & ", " & Img (Disc_Idx - 1));
         Emit_Inst (Ctx.E, LV & " = load.i64 " & EP & ", align " & Al_I64 (Ctx));
         Loc_Out := To_Unbounded_String (LV);
         return True;
      end Load_Ext_Disc;

      function Check_Raw_K (K : Unsigned_32) return Boolean is
      begin
         if not Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, K) then
            return False;
         end if;
         declare
            SD : constant Saved_Disc_Info := Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, K);
         begin
            if Length (SD.Ext_Arr_Sym) > 0 then
               return Load_Ext_Disc (To_String (SD.Ext_Arr_Sym));
            end if;
            if Disc_Idx > SD.Count or else Disc_Idx > Str_Vecs.Length (SD.Ptrs) then
               return False;
            end if;
            declare
               PT : constant String := To_String (Str_Vecs.Element (SD.Pir_Types, Disc_Idx - 1));
            begin
               if SD.Is_Global or else SD.Owner_Subp = Ctx.Cur_Subp_Key then
                  declare
                     LV : constant String :=
                       Load_Saved_Slot (Ctx, To_String (Str_Vecs.Element (SD.Ptrs, Disc_Idx - 1)), PT,
                         Nat_Vecs.Element (SD.Aligns, Disc_Idx - 1), SD.Is_Global);
                  begin
                     Loc_Out := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, LV, PT, Disc_Type));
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
                           Emit_Inst (Ctx.E, Arr & " = load.ptr " & FP & ", align " & Al_Ptr (Ctx));
                           Emit_Inst (Ctx.E, EP & " = elem_ptr i64, " & Arr & ", " & Img (Disc_Idx - 1));
                           Emit_Inst (Ctx.E, LV & " = load.i64 " & EP & ", align " & Al_I64 (Ctx));
                           Loc_Out := To_Unbounded_String (LV);
                           return True;
                        end;
                     end if;
                  end;
               end if;
            end;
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
      Found   := False;
      if Is_Void_Tree (Rec_Type) then
         return;
      end if;
      if Check_K (Tree_Key (Rec_Type)) then
         Out_Reg := Loc_Out;
         Found   := True;
         return;
      end if;
      declare
         RT : constant TREE := Subst_Resolve_Type (Ctx, Rec_Type);
      begin
         if not Is_Void_Tree (RT) and then RT /= Rec_Type and then Check_K (Tree_Key (RT)) then
            Out_Reg := Loc_Out;
            Found   := True;
            return;
         end if;
         -- Cross-CU fallback: external library named constrained record subtype exported as @ada_sd__...
         if not Is_Void_Tree (RT) and then not U32_Sets.Contains (Ctx.Elab_Active_Types, Tree_Key (RT))
           and then Is_Named_Subtype_Node (Ctx, RT) and then Has_Dynamic_Rec_Discs (Ctx, RT)
         then
            declare
               SN : constant TREE := D (XD_SOURCE_NAME, RT);
            begin
               if Is_Library_Level (SN) and then not Is_Predefined_Region_Name (SN) then
                  if Load_Ext_Disc ("@ada_sd__" & Qualified_Ada_Name (SN)) then
                     Out_Reg := Loc_Out;
                     Found   := True;
                     return;
                  end if;
               end if;
            end;
         end if;
      end;
   end Try_Load_Saved_Disc_I64;

   procedure Bind_Record_Discs_For_Component
     (Ctx      : Context;
      Rec_Ptr  : String;
      Rec_Type : TREE;
      Scope    : in out Temp_Var_Scope)
   is
      BT : constant TREE := Subst_Base_Type (Ctx, Rec_Type);
      DS : constant TREE := Rec_Disc_S (BT);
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
                        if Field_Maps.Contains (Ctx.Fields, CK) then
                           declare
                              FE : constant Field_Entry := Field_Maps.Element (Ctx.Fields, CK);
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
                                      ", align " & Img (Max_Nat (1, Min_Nat (DTI.Align, Natural (Sel_Int (FE.Has_Explicit_Offset, 1, Integer (DTI.Align)))))));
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
     (Ctx        : Context;
      Obj_Id     : TREE;
      Obj_Type   : TREE;
      Is_Global  : Boolean;
      Export_All : Boolean)
   is
      Can_Id : constant TREE := Canonical_Def (Obj_Id);
      Key    : constant Unsigned_32 := Tree_Key (Can_Id);
      RT_O   : constant TREE := Subst_Resolve_Type (Ctx, Obj_Type);
      Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
      QName_U : Unbounded_String := Null_Unbounded_String;

      procedure Capture_Or_Export_SR
        (SR      : in out Saved_Range_Info;
         Cap_Tag : String;
         Exp_Sym : String)
      is
         PT : constant String := To_String (SR.Pir_Type);
         Al : constant Natural := Max_Nat (1, SR.Align);
         CK : constant Unsigned_32 := Inst_Tagged_Key (Key, Tag & Cap_Tag);
         CS : Natural;
      begin
         if Is_Global and then Exp_Sym'Length > 0 then
            declare
               LoV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), PT, Al, True);
               HiV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), PT, Al, True);
               GA  : constant String := Next_Reg (Ctx.E, "vsrga");
            begin
               Add_Global_Decl (Ctx.E, Exp_Sym,
                 Format_Data_Zero ("export", Exp_Sym, "array(2, " & PT & ")", Al));
               Emit_Inst (Ctx.E, GA & " = addr " & Exp_Sym);
               Emit_Store_Range_Pair (Ctx, GA, LoV, HiV, PT, Al, "vsrg");
               SR.Ext_Pair_Sym := To_Unbounded_String (Exp_Sym);
            end;
         else
            if not SR.Is_Global then
               CS := Find_Frame_Cap_Slot (Ctx, CK);
            else
               CS := 0;
            end if;
            if CS > 0 then
               declare
                  LoV  : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), PT, Al, False);
                  HiV  : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), PT, Al, False);
                  Pair : constant String := Next_Reg (Ctx.E, "vsrpr");
               begin
                  Emit_Entry_Alloca (Ctx.E, Pair & " = alloca array(2, " & PT & "), align " & Img (Al));
                  Emit_Store_Range_Pair (Ctx, Pair, LoV, HiV, PT, Al, "vsrp");
                  Emit_Capture_To_Frame_Slot (Ctx, CS, Pair, "vsrcf");
                  SR.Cap_Slot := CS;
               end;
            end if;
         end if;
      end Capture_Or_Export_SR;

      procedure Capture_Or_Export_SD
        (SD      : in out Saved_Disc_Info;
         Rec_T   : TREE;
         Exp_Sym : String)
      is
         DTs   : Tree_Vecs.Vector;
         CK    : constant Unsigned_32 := Inst_Tagged_Key (Key, Tag & "_vr");
         Arr_N : constant Natural := Max_Nat (8, SD.Count);
         CS    : Natural;
      begin
         Collect_Record_Disc_Types (Ctx, Rec_T, DTs);
         if Is_Global and then Exp_Sym'Length > 0 then
            declare
               GA : constant String := Next_Reg (Ctx.E, "vsdga");
            begin
               Add_Global_Decl (Ctx.E, Exp_Sym, Format_Data_Zero ("export", Exp_Sym, "array(" & Img (Arr_N) & ", i64)", Target_Scalar_Align (Ctx, 8)));
               Emit_Inst (Ctx.E, GA & " = addr " & Exp_Sym);
               Emit_Store_Disc_Array (Ctx, GA, SD, DTs, Is_Glob => True, Prefix => "vsdep");
               SD.Ext_Arr_Sym := To_Unbounded_String (Exp_Sym);
            end;
         else
            if not SD.Is_Global then
               CS := Find_Frame_Cap_Slot (Ctx, CK);
            else
               CS := 0;
            end if;
            if CS > 0 then
               declare
                  Arr : constant String := Next_Reg (Ctx.E, "vsdar");
               begin
                  Emit_Entry_Alloca (Ctx.E, Arr & " = alloca array(" & Img (Arr_N) & ", i64), align " & Al_I64 (Ctx));
                  Emit_Store_Disc_Array (Ctx, Arr, SD, DTs, Is_Glob => False, Prefix => "vsdep");
                  Emit_Capture_To_Frame_Slot (Ctx, CS, Arr, "vsdcf");
                  SD.Cap_Slot := CS;
               end;
            end if;
         end if;
      end Capture_Or_Export_SD;
   begin
      if Is_Void_Tree (RT_O) then
         return;
      end if;
      if Is_Global and then Export_All and then Is_Library_Level (Can_Id) then
         QName_U := To_Unbounded_String (Qualified_Ada_Name (Can_Id));
      end if;
      declare
         QName : constant String := To_String (QName_U);
         RK    : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (RT_O), Tag);
      begin
         if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, RK) then
            declare
               SR : Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, RK);
            begin
               Capture_Or_Export_SR (SR, "_vr", Sel_Str (QName'Length > 0, "@ada_vsr__" & QName, ""));
               Saved_Range_Maps.Include (Ctx.Saved_Var_Ranges, Inst_Tagged_Key (Key, Tag), SR);
            end;
         elsif Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, RK) then
            declare
               SD : Saved_Disc_Info := Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, RK);
            begin
               Capture_Or_Export_SD (SD, RT_O, Sel_Str (QName'Length > 0, "@ada_vsd__" & QName, ""));
               Saved_Disc_Maps.Include (Ctx.Saved_Var_Discs, Inst_Tagged_Key (Key, Tag), SD);
            end;
         elsif KIND (RT_O) = DN_CONSTRAINED_ACCESS then
            declare
               DT_O : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_O));
               DK_O : Unsigned_32 := 0;
            begin
               if not Is_Void_Tree (DT_O) then
                  DK_O := Inst_Tagged_Key (Tree_Key (DT_O), Tag);
                  if Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, DK_O) then
                     declare
                        SD : Saved_Disc_Info := Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, DK_O);
                     begin
                        Capture_Or_Export_SD (SD, DT_O, Sel_Str (QName'Length > 0, "@ada_vsd__" & QName, ""));
                        Saved_Disc_Maps.Include (Ctx.Saved_Var_Discs, Inst_Tagged_Key (Key, Tag), SD);
                     end;
                  elsif Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, DK_O) then
                     declare
                        SR : Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, DK_O);
                     begin
                        Capture_Or_Export_SR (SR, "_vr", Sel_Str (QName'Length > 0, "@ada_vsr__" & QName, ""));
                        Saved_Range_Maps.Include (Ctx.Saved_Var_Ranges, Inst_Tagged_Key (Key, Tag), SR);
                     end;
                  elsif KIND (DT_O) = DN_CONSTRAINED_ARRAY then
                     declare
                        DTI : constant Type_Info := Get_Type_Info (Ctx, DT_O);
                     begin
                        for D_I in 1 .. Min_Nat (DTI.NDims, Max_Array_Dims) loop
                           if not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) and then not DTI.Dims (D_I).Is_Static then
                              declare
                                 IT_R : constant TREE := Subst_Resolve_Type (Ctx, DTI.Dims (D_I).Idx_Type);
                                 IK   : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (IT_R), Tag);
                              begin
                                 if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, IK) then
                                    declare
                                       SR : Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, IK);
                                    begin
                                       Capture_Or_Export_SR (SR, "_vd" & Img (D_I),
                                         Sel_Str (QName'Length > 0, "@ada_vsr__" & QName & "__d" & Img (D_I), ""));
                                       Saved_Range_Maps.Include (Ctx.Saved_Var_Acc_Ranges, Inst_Tagged_Key (Key, Tag & "_vd" & Img (D_I)), SR);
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
     (Ctx    : Context;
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

         procedure Export_One_Range (RK : Unsigned_32; Sym : String) is
         begin
            if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, RK) then
               declare
                  SR  : Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, RK);
                  PT  : constant String := To_String (SR.Pir_Type);
                  Al  : constant Natural := Max_Nat (1, SR.Align);
                  LoV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), PT, Al, True);
                  HiV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), PT, Al, True);
                  GA  : constant String := Next_Reg (Ctx.E, "isga");
               begin
                  if SR.Is_Global and then Length (SR.Ext_Pair_Sym) = 0 then
                     Add_Global_Decl (Ctx.E, Sym, Format_Data_Zero ("export", Sym, "array(2, " & PT & ")", Al));
                     Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                     Emit_Store_Range_Pair (Ctx, GA, LoV, HiV, PT, Al, "isg");
                     SR.Ext_Pair_Sym := To_Unbounded_String (Sym);
                     Store_Saved_Type_Range (Ctx, Tree_Key (RT), SR);
                  end if;
               end;
            end if;
         end Export_One_Range;
      begin
         if Has_Dynamic_Scalar_Range (RT) then
            Export_One_Range (K, "@ada_sr__" & QNm);
         elsif Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, K) and then Has_Dynamic_Rec_Discs (Ctx, RT) then
            declare
               SD    : Saved_Disc_Info := Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, K);
               DTs   : Tree_Vecs.Vector;
               Sym   : constant String := "@ada_sd__" & QNm;
               Arr_N : constant Natural := Max_Nat (8, SD.Count);
               GA    : constant String := Next_Reg (Ctx.E, "isda");
            begin
               if SD.Is_Global and then Length (SD.Ext_Arr_Sym) = 0 then
                  Collect_Record_Disc_Types (Ctx, RT, DTs);
                  Add_Global_Decl (Ctx.E, Sym, Format_Data_Zero ("export", Sym, "array(" & Img (Arr_N) & ", i64)", Target_Scalar_Align (Ctx, 8)));
                  Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                  Emit_Store_Disc_Array (Ctx, GA, SD, DTs, Is_Glob => True, Prefix => "isd");
                  SD.Ext_Arr_Sym := To_Unbounded_String (Sym);
                  Store_Saved_Type_Disc (Ctx, Tree_Key (RT), SD);
               end if;
            end;
         elsif KIND (RT) = DN_CONSTRAINED_ARRAY then
            declare
               ATI : constant Type_Info := Get_Type_Info (Ctx, RT);
            begin
               for D_I in 1 .. Min_Nat (ATI.NDims, Max_Array_Dims) loop
                  if not Is_Void_Tree (ATI.Dims (D_I).Idx_Type) and then not ATI.Dims (D_I).Is_Static then
                     declare
                        IT_R : constant TREE := Subst_Resolve_Type (Ctx, ATI.Dims (D_I).Idx_Type);
                        IK   : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (IT_R), Tag);
                     begin
                        if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, IK) then
                           declare
                              SR  : Saved_Range_Info := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, IK);
                              PT  : constant String := To_String (SR.Pir_Type);
                              Al  : constant Natural := Max_Nat (1, SR.Align);
                              Sym : constant String := "@ada_sr__" & QNm & "__d" & Img (D_I);
                              LoV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Lo_Ptr), PT, Al, True);
                              HiV : constant String := Load_Saved_Slot (Ctx, To_String (SR.Hi_Ptr), PT, Al, True);
                              GA  : constant String := Next_Reg (Ctx.E, "iaga");
                           begin
                              if SR.Is_Global then
                                 Add_Global_Decl (Ctx.E, Sym, Format_Data_Zero ("export", Sym, "array(2, " & PT & ")", Al));
                                 Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                                 Emit_Store_Range_Pair (Ctx, GA, LoV, HiV, PT, Al, "iag");
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end loop;
            end;
         end if;
      end;
   end Export_Inherited_Type_Constraints;

   procedure Push_Var_Saved_Overlay
     (Ctx       : Context;
      Obj_Node  : TREE;
      Obj_Type  : TREE;
      Ov        : out Var_Saved_Overlay)
   is
      Loc_Ov : Var_Saved_Overlay;
      Cur_N  : TREE := Obj_Node;
      OD     : TREE := CONST_VOID;

      procedure Overlay_Range (TK : Unsigned_32; SR : Saved_Range_Info) is
      begin
         if Loc_Ov.Rng_Count < Max_Array_Dims then
            Loc_Ov.Rng_Count := Loc_Ov.Rng_Count + 1;
            Loc_Ov.Rngs (Loc_Ov.Rng_Count).Key := TK;
            if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, TK) then
               Loc_Ov.Rngs (Loc_Ov.Rng_Count).Had_Orig := True;
               Loc_Ov.Rngs (Loc_Ov.Rng_Count).Orig     := Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, TK);
            end if;
            Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, TK, SR);
         end if;
      end Overlay_Range;

      procedure Overlay_Disc (DK : Unsigned_32; SD : Saved_Disc_Info) is
      begin
         Loc_Ov.Disc_Key := DK;
         if Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, DK) then
            Loc_Ov.Had_Disc  := True;
            Loc_Ov.Orig_Disc := Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, DK);
         end if;
         Saved_Disc_Maps.Include (Ctx.Saved_Type_Discs, DK, SD);
      end Overlay_Disc;
   begin
      Ov := Loc_Ov;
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
         if (KIND (OD) = DN_VARIABLE_ID or else KIND (OD) = DN_CONSTANT_ID)
           and then DB (SM_RENAMES_OBJ, OD)
           and then not Is_Void_Tree (D (SM_INIT_EXP, OD))
         then
            declare
               Tag_H : constant String := To_String (Ctx.Gen_Inst_Tag);
               RK_H  : constant Unsigned_32 := Tree_Key (OD);
               RK_T  : constant Unsigned_32 := Inst_Tagged_Key (RK_H, Tag_H);
            begin
               exit when Saved_Range_Maps.Contains (Ctx.Saved_Var_Ranges, RK_T)
                 or else Saved_Range_Maps.Contains (Ctx.Saved_Var_Ranges, RK_H)
                 or else Saved_Disc_Maps.Contains (Ctx.Saved_Var_Discs, RK_T)
                 or else Saved_Disc_Maps.Contains (Ctx.Saved_Var_Discs, RK_H)
                 or else Saved_Range_Maps.Contains (Ctx.Saved_Var_Acc_Ranges, Inst_Tagged_Key (RK_H, Tag_H & "_vd1"))
                 or else Saved_Range_Maps.Contains (Ctx.Saved_Var_Acc_Ranges, Inst_Tagged_Key (RK_H, "_vd1"));
            end;
            Cur_N := D (SM_INIT_EXP, OD);
         else
            exit;
         end if;
      end loop;
      if Is_Void_Tree (OD) or else (KIND (OD) /= DN_VARIABLE_ID and then KIND (OD) /= DN_CONSTANT_ID and then KIND (OD) /= DN_COMPONENT_ID) then
         return;
      end if;
      if KIND (OD) = DN_COMPONENT_ID then
         Loc_Ov.Has_Comp_Key  := True;
         Loc_Ov.Prev_Comp_Key := Ctx.Cur_Comp_Key;
         Ctx.Cur_Comp_Key     := Tree_Key (OD);
      end if;
      declare
         Tag    : constant String := To_String (Ctx.Gen_Inst_Tag);
         OK_Raw : constant Unsigned_32 := Tree_Key (OD);
         OK     : constant Unsigned_32 := Inst_Tagged_Key (OK_Raw, Tag);
         RT_A   : TREE;
         Eff_OK : Unsigned_32;
      begin
         if not Is_Void_Tree (Obj_Type) then
            RT_A := Subst_Resolve_Type (Ctx, Obj_Type);
         else
            RT_A := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, OD));
         end if;
         if Saved_Range_Maps.Contains (Ctx.Saved_Var_Ranges, OK) or else Saved_Disc_Maps.Contains (Ctx.Saved_Var_Discs, OK) then
            Eff_OK := OK;
         else
            Eff_OK := OK_Raw;
         end if;
         if Is_Void_Tree (RT_A) then
            return;
         end if;
         if Saved_Range_Maps.Contains (Ctx.Saved_Var_Ranges, Eff_OK) then
            declare
               Tgt_T : TREE := RT_A;
            begin
               if KIND (RT_A) = DN_CONSTRAINED_ACCESS then
                  Tgt_T := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_A));
               end if;
               if not Is_Void_Tree (Tgt_T) then
                  Overlay_Range (Inst_Tagged_Key (Tree_Key (Tgt_T), Tag), Saved_Range_Maps.Element (Ctx.Saved_Var_Ranges, Eff_OK));
               end if;
            end;
            Ov := Loc_Ov;
            return;
         elsif Saved_Disc_Maps.Contains (Ctx.Saved_Var_Discs, Eff_OK) then
            declare
               Tgt_T : TREE := RT_A;
            begin
               if KIND (RT_A) = DN_CONSTRAINED_ACCESS then
                  Tgt_T := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, RT_A));
               end if;
               if not Is_Void_Tree (Tgt_T) then
                  Overlay_Disc (Inst_Tagged_Key (Tree_Key (Tgt_T), Tag), Saved_Disc_Maps.Element (Ctx.Saved_Var_Discs, Eff_OK));
               end if;
            end;
            Ov := Loc_Ov;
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
                     for D_I in 1 .. Min_Nat (DTI.NDims, Max_Array_Dims) loop
                        if not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) and then not DTI.Dims (D_I).Is_Static then
                           declare
                              IT_R : constant TREE := Subst_Resolve_Type (Ctx, DTI.Dims (D_I).Idx_Type);
                              VK1  : constant Unsigned_32 := Inst_Tagged_Key (OK_Raw, Tag & "_vd" & Img (D_I));
                              VK2  : constant Unsigned_32 := Inst_Tagged_Key (OK_Raw, "_vd" & Img (D_I));
                           begin
                              if Saved_Range_Maps.Contains (Ctx.Saved_Var_Acc_Ranges, VK1) then
                                 Overlay_Range (Inst_Tagged_Key (Tree_Key (IT_R), Tag), Saved_Range_Maps.Element (Ctx.Saved_Var_Acc_Ranges, VK1));
                                 Hit := True;
                              elsif Saved_Range_Maps.Contains (Ctx.Saved_Var_Acc_Ranges, VK2) then
                                 Overlay_Range (Inst_Tagged_Key (Tree_Key (IT_R), Tag), Saved_Range_Maps.Element (Ctx.Saved_Var_Acc_Ranges, VK2));
                                 Hit := True;
                              end if;
                           end;
                        end if;
                     end loop;
                     if Hit then
                        Ov := Loc_Ov;
                        return;
                     end if;
                  end;
               end if;
            end;
         end if;

         -- Cross-CU external library object with inline dynamic constraint (@ada_vsr__ / @ada_vsd__)
         if not Var_Maps.Contains (Ctx.Vars, OK_Raw) and then Is_Library_Level (OD) and then not Is_Predefined_Region_Name (OD) then
            declare
               Obj_OT : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, OD));
               QNm    : constant String := Qualified_Ada_Name (OD);
            begin
               if not Is_Void_Tree (Obj_OT) and then not Is_Named_Subtype_Node (Ctx, Obj_OT) then
                  if Has_Dynamic_Scalar_Range (Obj_OT) then
                     declare
                        TI   : constant Type_Info := Get_Type_Info (Ctx, Obj_OT);
                        SR   : Saved_Range_Info;
                        Is_D : constant Boolean := KIND (Obj_OT) = DN_INTEGER or else KIND (Obj_OT) = DN_ENUMERATION;
                     begin
                        SR.Ext_Pair_Sym := To_Unbounded_String ("@ada_vsr__" & QNm);
                        SR.Pir_Type     := To_Unbounded_String (Sel_Str (Is_D, "i64", To_String (TI.Pir_Type)));
                        if Is_D then
                           SR.Align := Target_Scalar_Align (Ctx, 8);
                        else
                           SR.Align := Max_Nat (1, TI.Align);
                        end if;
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
                                 TI   : constant Type_Info := Get_Type_Info (Ctx, DT_O);
                                 SR   : Saved_Range_Info;
                                 Is_D : constant Boolean := KIND (DT_O) = DN_INTEGER or else KIND (DT_O) = DN_ENUMERATION;
                              begin
                                 SR.Ext_Pair_Sym := To_Unbounded_String ("@ada_vsr__" & QNm);
                                 SR.Pir_Type     := To_Unbounded_String (Sel_Str (Is_D, "i64", To_String (TI.Pir_Type)));
                                 if Is_D then
                                    SR.Align := Target_Scalar_Align (Ctx, 8);
                                 else
                                    SR.Align := Max_Nat (1, TI.Align);
                                 end if;
                                 SR.Is_Global    := True;
                                 Overlay_Range (Inst_Tagged_Key (Tree_Key (DT_O), Tag), SR);
                              end;
                           elsif KIND (DT_O) = DN_CONSTRAINED_ARRAY then
                              declare
                                 DTI : constant Type_Info := Get_Type_Info (Ctx, DT_O);
                              begin
                                 for D_I in 1 .. Min_Nat (DTI.NDims, Max_Array_Dims) loop
                                    if not Is_Void_Tree (DTI.Dims (D_I).Idx_Type) and then not DTI.Dims (D_I).Is_Static then
                                       declare
                                          IT_R : constant TREE := Subst_Resolve_Type (Ctx, DTI.Dims (D_I).Idx_Type);
                                          SR   : Saved_Range_Info;
                                       begin
                                          SR.Ext_Pair_Sym := To_Unbounded_String ("@ada_vsr__" & QNm & "__d" & Img (D_I));
                                          SR.Pir_Type     := To_Unbounded_String ("i64");
                                          SR.Align        := Target_Scalar_Align (Ctx, 8);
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
      Ov := Loc_Ov;
   end Push_Var_Saved_Overlay;

   procedure Pop_Var_Saved_Overlay
     (Ctx : Context;
      Ov  : Var_Saved_Overlay)
   is
   begin
      for I in reverse 1 .. Ov.Rng_Count loop
         if Ov.Rngs (I).Had_Orig then
            Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, Ov.Rngs (I).Key, Ov.Rngs (I).Orig);
         else
            Saved_Range_Maps.Exclude (Ctx.Saved_Type_Ranges, Ov.Rngs (I).Key);
         end if;
      end loop;
      if Ov.Disc_Key /= 0 then
         if Ov.Had_Disc then
            Saved_Disc_Maps.Include (Ctx.Saved_Type_Discs, Ov.Disc_Key, Ov.Orig_Disc);
         else
            Saved_Disc_Maps.Exclude (Ctx.Saved_Type_Discs, Ov.Disc_Key);
         end if;
      end if;
      if Ov.Has_Comp_Key then
         Ctx.Cur_Comp_Key := Ov.Prev_Comp_Key;
      end if;
   end Pop_Var_Saved_Overlay;

   procedure Emit_Range_Check
     (Ctx         : Context;
      Val_Reg     : String;
      Val_Pir_Ty  : String;
      Sub_Type    : TREE;
      Tag         : String := "";
      Force_Check : Boolean := False;
      Has_Known   : Boolean := False;
      Known_Lo    : Integer_64 := 0;
      Known_Hi    : Integer_64 := 0)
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
         Found_SR        : Boolean;
      begin
         Try_Load_Saved_Range (Ctx, R, SR_PT, LR0, HR0, Found_SR);
         if Found_SR then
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
                        Eval_Fixed_Ticks_Exact_Checked (V2, R, I2, O2, Force_64 => True, Allow_Upper_Bound_Clamp => True);
                        if (O1 and then I1 = Integer_64'Last) or else (O2 and then I2 = Integer_64'First) then
                           Emit_Always_Raise (Ctx, Tag => Tag, Prefix => "fx_u");
                        elsif I1 > Integer_64'First or else I2 < Integer_64'Last then
                           Emit_I64_Bounds_Check (Ctx, V64, Img (Long_Integer (I1)), Img (Long_Integer (I2)), Tag => Tag);
                        end if;
                     end;
                  else
                     declare
                        L_R : constant String := Cg_Expr_Scalar.Emit_Fixed_Expr_To_Ticks (Ctx, E1, R, "i64");
                        H_R : constant String := Cg_Expr_Scalar.Emit_Fixed_Expr_To_Ticks (Ctx, E2, R, "i64");
                     begin
                        Emit_I64_Bounds_Check (Ctx, V64, L_R, H_R, Tag => Tag);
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
                        F1_Raw  : constant IEEE_Float_64 := Eval_Float64 (V1);
                        F2_Raw  : constant IEEE_Float_64 := Eval_Float64 (V2);
                        -- P3-2.7: when checking f64 value against an f32 subtype, round static bounds to f32 first
                        -- so S(Long_Float(S'Last)) does not fail against f64(0.1) != f64(f32(0.1))!
                        F1      : IEEE_Float_64 := F1_Raw;
                        F2      : IEEE_Float_64 := F2_Raw;
                     begin
                        if Scalar_Bits (R) <= 32 and then Val_Pir_Ty = "f64"
                          and then F1_Raw = F1_Raw and then abs F1_Raw <= F32_Max_Val
                        then
                           F1 := IEEE_Float_64 (Float (F1_Raw));
                        end if;
                        if Scalar_Bits (R) <= 32 and then Val_Pir_Ty = "f64"
                          and then F2_Raw = F2_Raw and then abs F2_Raw <= F32_Max_Val
                        then
                           F2 := IEEE_Float_64 (Float (F2_Raw));
                        end if;
                        -- Skip range check ONLY when R is genuinely unconstrained (its SM_RANGE
                        -- is identical to its base type's SM_RANGE, i.e. no explicit range constraint
                        -- anywhere in its subtype/derivation chain) and width matches (Machine_Overflows = False).
                        declare
                           BT : constant TREE := D (SM_BASE_TYPE, R);
                           Is_Unconstrained_Float : constant Boolean :=
                             not Is_Void_Tree (BT)
                             and then KIND (BT) = DN_FLOAT
                             and then Rng = D (SM_RANGE, BT);
                        begin
                           if not Force_Check
                             and then Is_Unconstrained_Float
                             and then ((Val_Pir_Ty = "f64" and then Scalar_Bits (R) >= 64)
                                       or else (Val_Pir_Ty = "f32" and then Scalar_Bits (R) <= 32))
                           then
                              return;
                           end if;
                        end;
                        declare
                           L_C : constant String := Emit_Float_Const_Safe (Ctx, F1, Val_Pir_Ty, "fllc", Raise_On_Overflow => False);
                           H_C : constant String := Emit_Float_Const_Safe (Ctx, F2, Val_Pir_Ty, "flhc", Raise_On_Overflow => False);
                        begin
                           Emit_Float_Bounds_Check (Ctx, Val_Reg, Val_Pir_Ty, L_C, H_C, Tag => Tag);
                        end;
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
      Get_Discrete_Bounds_Ctx (Ctx, R, St, Lo, Hi);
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
                     begin
                        Emit_I64_Bounds_Check (Ctx, V64, L64, H64, Tag => Tag);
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
         Lt_Op   : constant String := A83_Strings.Sel_Str (Is_U, "cmp_lt_u.", "cmp_lt_s.");
         Gt_Op   : constant String := A83_Strings.Sel_Str (Is_U, "cmp_gt_u.", "cmp_gt_s.");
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
            Need_Lo : Boolean := Lo > Full_Lo;
            Need_Hi : Boolean := Hi < Full_Hi;
            C1, C2, Bad : Unbounded_String;
         begin
            if Has_Known and then not Force_Check then
               if Known_Lo >= Lo then
                  Need_Lo := False;
               end if;
               if Known_Hi <= Hi then
                  Need_Hi := False;
               end if;
            end if;
            if Need_Lo and then Need_Hi then
               declare
                  Span_U  : constant Unsigned_64 := U64_Mod (Hi) - U64_Mod (Lo);
                  Off_Reg : Unbounded_String;
               begin
                  if Lo = 0 then
                     Off_Reg := To_Unbounded_String (Val_Reg);
                  else
                     declare
                        OReg : constant String := Next_Reg (Ctx.E, "roff");
                     begin
                        Emit_Inst (Ctx.E, OReg & " = sub." & Val_Pir_Ty & " " &
                          Val_Reg & ", " & Cg_Expr_Scalar.Format_Int_Imm_For_Pir (Lo, Val_Pir_Ty));
                        Off_Reg := To_Unbounded_String (OReg);
                     end;
                  end if;
                  Bad := To_Unbounded_String (Next_Reg (Ctx.E, "rbad"));
                  Emit_Inst (Ctx.E, To_String (Bad) & " = cmp_gt_u." & Val_Pir_Ty & " " &
                    To_String (Off_Reg) & ", " & Format_U64_Imm_For_Pir (Span_U));
                  Emit_Check_Fail_If (Ctx, To_String (Bad), Tag => Tag);
               end;
            elsif Need_Lo then
               C1 := To_Unbounded_String (Next_Reg (Ctx.E, "rlo"));
               Emit_Inst (Ctx.E, To_String (C1) & " = " & Lt_Op & Val_Pir_Ty & " " &
                 Val_Reg & ", " & Img (Long_Integer (Lo)));
               Emit_Check_Fail_If (Ctx, To_String (C1), Tag => Tag);
            elsif Need_Hi then
               C2 := To_Unbounded_String (Next_Reg (Ctx.E, "rhi"));
               Emit_Inst (Ctx.E, To_String (C2) & " = " & Gt_Op & Val_Pir_Ty & " " &
                 Val_Reg & ", " & Img (Long_Integer (Hi)));
               Emit_Check_Fail_If (Ctx, To_String (C2), Tag => Tag);
            end if;
         end;
      end;
   end Emit_Range_Check;

   procedure Emit_Exact_Bounds_Check
     (Ctx    : Context;
      F1, L1 : Str_Array_4;
      F2, L2 : Str_Array_4;
      NDims  : Natural)
   is
   begin
      if not Ctx.Enable_Checks then
         return;
      end if;
      for D_I in 1 .. Min_Nat (NDims, Max_Array_Dims) loop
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
     (Ctx      : Context;
      First_64 : String;
      Last_64  : String;
      Idx_Type : TREE)
   is
      IT       : constant TREE := Subst_Resolve_Type (Ctx, Idx_Type);
      St       : Boolean := False;
      Lo, Hi   : Integer_64 := 0;
      FV, LV   : Integer_64 := 0;
      F_Lit    : Boolean := False;
      L_Lit    : Boolean := False;
      F_Ok     : Boolean := False;
      L_Ok     : Boolean := False;
   begin
      if not Ctx.Enable_Checks or else Is_Void_Tree (Idx_Type) then
         return;
      end if;
      if not Is_Void_Tree (IT) and then Is_Discrete_Type (IT) and then not Has_Saved_Type_Range (Ctx, IT) then
         Get_Discrete_Bounds_Ctx (Ctx, IT, St, Lo, Hi);
         if St then
            Try_Parse_I64_Lit (First_64, FV, F_Lit);
            Try_Parse_I64_Lit (Last_64, LV, L_Lit);
            F_Ok := F_Lit and then FV >= Lo and then FV <= Hi;
            L_Ok := L_Lit and then LV >= Lo and then LV <= Hi;
            if F_Ok and then L_Ok then
               return;
            end if;
         end if;
      end if;
      declare
         NE  : constant String := Next_Reg (Ctx.E, "nnne");
         L_C : constant String := Next_Label (Ctx.E, "nnc");
         L_O : constant String := Next_Label (Ctx.E, "nno");
      begin
         Emit_Inst (Ctx.E, NE & " = cmp_le_s.i64 " & First_64 & ", " & Last_64);
         Emit_Term (Ctx.E, "br " & NE & ", " & L_C & ", " & L_O);
         Emit_Label (Ctx.E, L_C);
         if not F_Ok then
            Emit_Range_Check (Ctx, First_64, "i64", Idx_Type);
         end if;
         if not L_Ok then
            Emit_Range_Check (Ctx, Last_64, "i64", Idx_Type);
         end if;
         Emit_Term (Ctx.E, "jmp " & L_O);
         Emit_Label (Ctx.E, L_O);
      end;
   end Emit_Non_Null_Index_Check;

   -- Emit a null pointer check on an access value
   procedure Emit_Null_Check (Ctx : Context; Ptr_Reg : String) is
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

   function Expr_Has_Discr_Core
     (Ctx           : Context;
      Node          : TREE;
      Depth         : Natural := 0;
      Include_Bound : Boolean := False) return Boolean
   is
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
                 and then (Include_Bound or else not Var_Maps.Contains (Ctx.Vars, Tree_Key (Def)));
            end;
         when DN_RANGE =>
            return Expr_Has_Discr_Core (Ctx, D (AS_EXP1, Node), Depth + 1, Include_Bound)
              or else Expr_Has_Discr_Core (Ctx, D (AS_EXP2, Node), Depth + 1, Include_Bound);
         when DN_INTEGER | DN_ENUMERATION =>
            return Expr_Has_Discr_Core (Ctx, D (SM_RANGE, Node), Depth + 1, Include_Bound);
         when DN_CONSTRAINED_ARRAY =>
            return Expr_Has_Discr_Core (Ctx, D (SM_INDEX_SUBTYPE_S, Node), Depth + 1, Include_Bound);
         when DN_CONSTRAINED_RECORD =>
            return Expr_Has_Discr_Core (Ctx, D (SM_NORMALIZED_DSCRMT_S, Node), Depth + 1, Include_Bound);
         when DN_CONSTRAINED_ACCESS =>
            return Expr_Has_Discr_Core (Ctx, D (SM_DESIG_TYPE, Node), Depth + 1, Include_Bound);
         when DN_SCALAR_S | DN_EXP_S =>
            declare
               L : SEQ_TYPE := LIST (Node);
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  if Expr_Has_Discr_Core (Ctx, It, Depth + 1, Include_Bound) then
                     return True;
                  end if;
               end loop;
               return False;
            end;
         when DN_PARENTHESIZED | DN_CONVERSION | DN_QUALIFIED =>
            return Expr_Has_Discr_Core (Ctx, D (AS_EXP, Node), Depth + 1, Include_Bound);
         when DN_FUNCTION_CALL =>
            return Expr_Has_Discr_Core (Ctx, D (SM_NORMALIZED_PARAM_S, Node), Depth + 1, Include_Bound);
         when others =>
            return False;
      end case;
   end Expr_Has_Discr_Core;

   function Expr_Has_Unbound_Discr (Ctx : Context; Node : TREE; Depth : Natural := 0) return Boolean is
   begin
      return Expr_Has_Discr_Core (Ctx, Node, Depth, Include_Bound => False);
   end Expr_Has_Unbound_Discr;

   procedure Emit_Record_Disc_Check_Core
     (Ctx           : Context;
      Rec_Ptr       : String;
      Con_Rec_T     : TREE;
      Raise_On_Fail : Boolean;
      Tag           : String := "";
      Match_Reg     : out Unbounded_String)
   is
      BT        : constant TREE := Subst_Base_Type (Ctx, Con_Rec_T);
      RTI       : constant Type_Info := Get_Type_Info (Ctx, BT);
      DS        : constant TREE := Rec_Disc_S (BT);
      ND        : constant TREE := D (SM_NORMALIZED_DSCRMT_S, Con_Rec_T);
      FIdx      : Natural := 0;
      Loc_Match : Unbounded_String := Null_Unbounded_String;
   begin
      Match_Reg := Null_Unbounded_String;
      if Is_Void_Tree (DS) or else Is_Void_Tree (ND) then
         return;
      end if;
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
                  Exp : TREE;
               begin
                  while not IS_EMPTY (NS) and then not IS_EMPTY (NDL) loop
                     POP (NS, DID);
                     POP (NDL, Exp);
                     declare
                        CT       : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, DID));
                        CTI      : constant Type_Info := Get_Type_Info (Ctx, CT);
                        DK       : constant Unsigned_32 := Lookup_Record_Field_Key (Ctx, Con_Rec_T, DID);
                        ER       : Unbounded_String;
                        Found_SD : Boolean;
                        Act64    : Unbounded_String;
                     begin
                        Try_Load_Saved_Disc_I64 (Ctx, Con_Rec_T, FIdx + 1, CT, ER, Found_SD);
                        if not Found_SD then
                           declare
                              EV : constant Expr_Val := Emit_Expr (Ctx, Exp, CT);
                           begin
                              ER := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Ada_Type));
                           end;
                        end if;
                        if Field_Maps.Contains (Ctx.Fields, DK) then
                           Act64 := To_Unbounded_String
                             (Cg_Expr_Composite.Emit_Load_Field_I64 (Ctx, Rec_Ptr, To_String (RTI.Pir_Type), Field_Maps.Element (Ctx.Fields, DK), CT, CTI));
                        else
                           declare
                              FP  : constant String := Next_Reg (Ctx.E, "dcfp");
                              Act : constant String := Next_Reg (Ctx.E, "dcav");
                           begin
                              Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (RTI.Pir_Type) & ", " & Rec_Ptr & ", " & Img (FIdx));
                              Emit_Inst (Ctx.E, Act & " = load." & To_String (CTI.Pir_Type) & " " & FP & ", align " & Img (CTI.Align));
                              Act64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Act, To_String (CTI.Pir_Type), CT));
                           end;
                        end if;
                        if Raise_On_Fail then
                           declare
                              Neq : constant String := Next_Reg (Ctx.E, "dcne");
                           begin
                              Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (Act64) & ", " & To_String (ER));
                              Emit_Check_Fail_If (Ctx, Neq, Tag);
                           end;
                        else
                           declare
                              Eq : constant String := Next_Reg (Ctx.E, "rmq");
                           begin
                              Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & To_String (Act64) & ", " & To_String (ER));
                              if FIdx = 0 then
                                 Loc_Match := To_Unbounded_String (Eq);
                              else
                                 declare
                                    A2 : constant String := Next_Reg (Ctx.E, "rma");
                                 begin
                                    Emit_Inst (Ctx.E, A2 & " = and.i8 " & To_String (Loc_Match) & ", " & Eq);
                                    Loc_Match := To_Unbounded_String (A2);
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                     FIdx := FIdx + 1;
                  end loop;
               end;
            end if;
         end loop;
      end;
      Match_Reg := Loc_Match;
   end Emit_Record_Disc_Check_Core;

   procedure Emit_Discriminant_Check
     (Ctx        : Context;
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
        and then Cg_Expr_Arrays.Is_Access_To_Uncon_Array (Ctx, RT_Orig)
      then
         -- LRM 3.8(4) / 4.6(11): constrained access-to-array exact bound check (skip if null)
         declare
            Sub_S  : constant TREE := D (SM_INDEX_SUBTYPE_S, RT);
            Is_N   : constant String := Next_Reg (Ctx.E, "acn");
            L_Do   : constant String := Next_Label (Ctx.E, "acd");
            L_Skip : constant String := Next_Label (Ctx.E, "acs");
            IL     : SEQ_TYPE;
            Idx_T  : TREE;
            Dim    : Natural := 0;
         begin
            if Is_Void_Tree (Sub_S) then
               return;
            end if;
            IL := LIST (Sub_S);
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
                       and then not Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Inst_Tagged_Key (Tree_Key (CI_R), Tag_S))
                       and then not Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Tree_Key (CI_R))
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
                  Emit_Inst (Ctx.E, FV & " = load.i64 " & FP & ", align " & Al_I64 (Ctx));
                  Emit_Inst (Ctx.E, LP & " = field_ptr @__ada_arr_desc, " & Rec_Ptr & ", " & Img (2 * Dim));
                  Emit_Inst (Ctx.E, LV & " = load.i64 " & LP & ", align " & Al_I64 (Ctx));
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
         DS  : constant TREE := Rec_Disc_S (BT);
         ND  : constant TREE := D (SM_NORMALIZED_DSCRMT_S, RT);
         RTI : constant Type_Info := Get_Type_Info (Ctx, BT);
         L_Skip : Unbounded_String;
      begin
         if Is_Void_Tree (DS) or else Is_Void_Tree (ND)
           or else (not Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, Inst_Tagged_Key (Tree_Key (RT), To_String (Ctx.Gen_Inst_Tag)))
                    and then not Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, Tree_Key (RT))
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
            Dummy_M : Unbounded_String;
         begin
            Emit_Record_Disc_Check_Core (Ctx, Rec_Ptr, RT, Raise_On_Fail => True, Tag => Tag, Match_Reg => Dummy_M);
         end;
         if Is_Access then
            Emit_Term (Ctx.E, "jmp " & To_String (L_Skip));
            Emit_Label (Ctx.E, To_String (L_Skip));
         end if;
      end;
   end Emit_Discriminant_Check;

   -- LRM 4.6(9) (c46043a, c46044a, c64103c/d): check that array component subtypes have matching constraints!
   procedure Emit_Subtypes_Match_Check
     (Ctx         : Context;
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
         Allow_Null_Equiv : Boolean := not For_Generic)
      is
         Gt_Op : constant String := A83_Strings.Sel_Str (Is_Float, "fcmp_ogt.f64 ", "cmp_gt_s.i64 ");
         Eq_Op : constant String := A83_Strings.Sel_Str (Is_Float, "fcmp_oeq.f64 ", "cmp_eq.i64 ");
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

      if (KIND (ST) = DN_INTEGER or else KIND (ST) = DN_ENUMERATION) and then (KIND (DT) = DN_INTEGER or else KIND (DT) = DN_ENUMERATION) then
         declare
            L1, H1, L2, H2 : Unbounded_String;
            T1, T2         : Unbounded_String;
            procedure Get_Sc_Bounds (T : TREE; PT, Lo, Hi : out Unbounded_String) is
               St     : Boolean;
               LoI, HiI : Integer_64;
               TI     : constant Type_Info := Get_Type_Info (Ctx, T);
               Loc_PT : Unbounded_String := TI.Pir_Type;
               Loc_Lo : Unbounded_String;
               Loc_Hi : Unbounded_String;
            begin
               Get_Discrete_Bounds_Ctx (Ctx, T, St, LoI, HiI);
               if St then
                  declare
                     Is_U : constant Boolean := Is_Unsigned_Scalar (T, To_String (Loc_PT));
                  begin
                     if not Cg_Expr_Scalar.Fits_In_Pir_Ty (LoI, To_String (Loc_PT), Is_U)
                       or else not Cg_Expr_Scalar.Fits_In_Pir_Ty (HiI, To_String (Loc_PT), Is_U)
                     then
                        Loc_PT := To_Unbounded_String ("i64");
                     end if;
                     Loc_Lo := To_Unbounded_String (Emit_Int_Const (Ctx, LoI, To_String (Loc_PT), "sml"));
                     Loc_Hi := To_Unbounded_String (Emit_Int_Const (Ctx, HiI, To_String (Loc_PT), "smh"));
                  end;
               else
                  declare
                     SR_PT, SR_Lo, SR_Hi : Unbounded_String;
                     Found_SR            : Boolean;
                  begin
                     Try_Load_Saved_Range (Ctx, T, SR_PT, SR_Lo, SR_Hi, Found_SR);
                     if Found_SR then
                        Loc_PT := SR_PT;
                        Loc_Lo := SR_Lo;
                        Loc_Hi := SR_Hi;
                     else
                        Emit_Discrete_Range (Ctx, D (SM_RANGE, T), Loc_PT, Loc_Lo, Loc_Hi);
                     end if;
                  end;
               end if;
               PT := Loc_PT;
               Lo := Loc_Lo;
               Hi := Loc_Hi;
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
               Emit_Check_Range_Equiv (A1, B1, A2, B2);
            end;
         end;

      elsif KIND (ST) = DN_CONSTRAINED_ARRAY and then KIND (DT) = DN_CONSTRAINED_ARRAY then
         declare
            STI : constant Type_Info := Get_Type_Info (Ctx, ST);
            DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
            ND  : constant Natural := Min_Nat (STI.NDims, DTI.NDims);
         begin
            for D_I in 1 .. ND loop
               declare
                  F1, L1, F2, L2 : Unbounded_String;
               begin
                  Emit_Index_Bounds (Ctx, STI.Dims (D_I).Idx_Type, F1, L1);
                  Emit_Index_Bounds (Ctx, DTI.Dims (D_I).Idx_Type, F2, L2);
                  Emit_Check_Range_Equiv (To_String (F1), To_String (L1), To_String (F2), To_String (L2));
               end;
            end loop;
            Emit_Subtypes_Match_Check (Ctx, STI.Elem_Type, DTI.Elem_Type, Depth + 1, For_Generic);
         end;

      elsif KIND (ST) = DN_ARRAY and then KIND (DT) = DN_ARRAY then
         declare
            STI : constant Type_Info := Get_Type_Info (Ctx, ST);
            DTI : constant Type_Info := Get_Type_Info (Ctx, DT);
            ND  : constant Natural := Min_Nat (STI.NDims, DTI.NDims);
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
                        AT1        : TREE := CONST_VOID;
                        AT2        : TREE := CONST_VOID;
                        A1, A2     : Unbounded_String;
                        F_SD1, F_SD2 : Boolean;
                        Ne         : constant String := Next_Reg (Ctx.E, "sdne");
                     begin
                        if not Is_Void_Tree (E1) and then KIND (E1) in CLASS_EXP then
                           AT1 := Subst_Tree (Ctx, D (SM_EXP_TYPE, E1));
                        end if;
                        if not Is_Void_Tree (E2) and then KIND (E2) in CLASS_EXP then
                           AT2 := Subst_Tree (Ctx, D (SM_EXP_TYPE, E2));
                        end if;
                        Try_Load_Saved_Disc_I64 (Ctx, ST, D_I, AT1, A1, F_SD1);
                        if not F_SD1 then
                           declare
                              EV : constant Expr_Val := Emit_Expr (Ctx, E1);
                           begin
                              A1 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Ada_Type));
                           end;
                        end if;
                        Try_Load_Saved_Disc_I64 (Ctx, DT, D_I, AT2, A2, F_SD2);
                        if not F_SD2 then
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

      elsif (KIND (ST) = DN_ACCESS or else KIND (ST) = DN_CONSTRAINED_ACCESS)
        and then (KIND (DT) = DN_ACCESS or else KIND (DT) = DN_CONSTRAINED_ACCESS)
        and then (For_Generic or else KIND (ST) = KIND (DT))
      then
         Emit_Subtypes_Match_Check (Ctx, D (SM_DESIG_TYPE, ST), D (SM_DESIG_TYPE, DT), Depth + 1, For_Generic);

      elsif (KIND (ST) = DN_CONSTRAINED_RECORD and then KIND (DT) /= DN_CONSTRAINED_RECORD)
        or else (KIND (DT) = DN_CONSTRAINED_RECORD and then KIND (ST) /= DN_CONSTRAINED_RECORD)
        or else (KIND (ST) = DN_CONSTRAINED_ACCESS and then KIND (DT) /= DN_CONSTRAINED_ACCESS)
        or else (KIND (DT) = DN_CONSTRAINED_ACCESS and then KIND (ST) /= DN_CONSTRAINED_ACCESS)
      then
         Emit_Always_Raise (Ctx, Prefix => "smu");

      elsif (KIND (ST) = DN_FLOAT or else KIND (ST) = DN_FIXED) and then (KIND (DT) = DN_FLOAT or else KIND (DT) = DN_FIXED) then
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
                  V1L, V1H, V2L, V2H : Expr_Val;

                  procedure Get_Real_Bounds (T_Node : TREE; R_Node : TREE; VL, VH : out Expr_Val) is
                     SR_PT, L0, H0 : Unbounded_String;
                     Found_SR      : Boolean;
                     Loc_VL, Loc_VH : Expr_Val;
                  begin
                     Try_Load_Saved_Range (Ctx, T_Node, SR_PT, L0, H0, Found_SR);
                     if Found_SR then
                        Loc_VL.Kind := EK_Scalar; Loc_VL.Pir_Type := SR_PT; Loc_VL.Ada_Type := T_Node;
                        if To_String (SR_PT) = "f32" then
                           Loc_VL.Align := Target_Scalar_Align (Ctx, 4);
                        else
                           Loc_VL.Align := Target_Scalar_Align (Ctx, 8);
                        end if;
                        Loc_VL.Reg  := L0;
                        Loc_VH.Kind := EK_Scalar; Loc_VH.Pir_Type := SR_PT; Loc_VH.Ada_Type := T_Node; Loc_VH.Align := Loc_VL.Align;
                        Loc_VH.Reg  := H0;
                        VL := Loc_VL;
                        VH := Loc_VH;
                        return;
                     end if;
                     VL := Emit_Expr (Ctx, D (AS_EXP1, R_Node), T_Node);
                     VH := Emit_Expr (Ctx, D (AS_EXP2, R_Node), T_Node);
                  end Get_Real_Bounds;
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
                              return Cg_Expr_Scalar.Emit_F64_To_Fixed_Ticks (Ctx, To_String (EV.Reg), PT, FT_Ref, "i64");
                           else
                              return Emit_Int_Convert (Ctx, To_String (EV.Reg), PT, "i64",
                                Is_Unsigned => Is_Unsigned_Scalar (EV.Ada_Type, PT));
                           end if;
                        end To_Fixed_I64;
                     begin
                        declare
                           A1 : constant String := To_Fixed_I64 (V1L, ST);
                           B1 : constant String := To_Fixed_I64 (V1H, ST);
                           A2 : constant String := To_Fixed_I64 (V2L, DT);
                           B2 : constant String := To_Fixed_I64 (V2H, DT);
                        begin
                           Emit_Check_Range_Equiv (A1, B1, A2, B2);
                        end;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
   end Emit_Subtypes_Match_Check;

   function Emit_Record_Disc_Matches
     (Ctx       : Context;
      Rec_Ptr   : String;
      Con_Rec_T : TREE) return Unbounded_String
   is
      Acc : Unbounded_String;
   begin
      Emit_Record_Disc_Check_Core (Ctx, Rec_Ptr, Con_Rec_T, Raise_On_Fail => False, Match_Reg => Acc);
      return Acc;
   end Emit_Record_Disc_Matches;

   procedure Elab_Check_Constrained_Record
     (Ctx          : Context;
      R            : TREE;
      Depth        : Natural;
      Save_Allowed : Boolean)
   is
      BT          : constant TREE := Subst_Base_Type (Ctx, R);
      DS          : TREE := CONST_VOID;
      CS          : constant TREE := D (SM_NORMALIZED_DSCRMT_S, R);
      Bound_Discs : Temp_Var_Scope;
      SD          : Saved_Disc_Info;
      Disc_Ada_Ts : Tree_Vecs.Vector;
      Disc_Keys   : U32_Vecs.Vector;
      D_Idx : Natural := 0;
   begin
      if not Is_Void_Tree (BT)
        and then (KIND (BT) = DN_RECORD or else KIND (BT) = DN_PRIVATE or else KIND (BT) = DN_L_PRIVATE)
      then
         DS := D (SM_DISCRIMINANT_S, BT);
      end if;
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
                           Tree_Vecs.Append (Disc_Ada_Ts, DT);
                           U32_Vecs.Append (Disc_Keys, DK);
                           if Save_Allowed then
                              Save_Scalar_Slot (Ctx, VR, To_String (DTI.Pir_Type), DTI.Align, SP, SG);
                              SD.Count := D_Idx;
                              Str_Vecs.Append (SD.Ptrs, SP);
                              Str_Vecs.Append (SD.Pir_Types, DTI.Pir_Type);
                              Nat_Vecs.Append (SD.Aligns, DTI.Align);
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
               Arr_N  : constant Natural := Max_Nat (8, SD.Count);
               CS     : Natural;
            begin
               -- Export deterministic global [N x i64] for cross-CU library named constrained record subtypes
               if SD.Is_Global and then Is_Named_Subtype_Node (Ctx, R) and then Has_Dynamic_Rec_Discs (Ctx, R) then
                  declare
                     SN_R : constant TREE := D (XD_SOURCE_NAME, R);
                  begin
                     if Is_Library_Level (SN_R) and then not Is_Predefined_Region_Name (SN_R) then
                        declare
                           Sym : constant String := "@ada_sd__" & Qualified_Ada_Name (SN_R);
                           GA  : constant String := Next_Reg (Ctx.E, "sdga");
                        begin
                           Add_Global_Decl (Ctx.E, Sym, Format_Data_Zero ("export", Sym, "array(" & Img (Arr_N) & ", i64)", Target_Scalar_Align (Ctx, 8)));
                           Emit_Inst (Ctx.E, GA & " = addr " & Sym);
                           Emit_Store_Disc_Array (Ctx, GA, SD, Disc_Ada_Ts, Is_Glob => True, Prefix => "sdeg");
                           SD.Ext_Arr_Sym := To_Unbounded_String (Sym);
                        end;
                     end if;
                  end;
               end if;
               -- Capture local constrained-record discriminants into enclosing static-link frame (recursion & multi-inst safe!)
               if not SD.Is_Global then
                  CS := Find_Frame_Cap_Slot (Ctx, RK_Tag, Tree_Key (R));
               else
                  CS := 0;
               end if;
               if CS > 0 then
                  declare
                     Arr : constant String := Next_Reg (Ctx.E, "sdar");
                  begin
                     Emit_Entry_Alloca (Ctx.E, Arr & " = alloca array(" & Img (Arr_N) & ", i64), align " & Al_I64 (Ctx));
                     Emit_Store_Disc_Array (Ctx, Arr, SD, Disc_Ada_Ts, Is_Glob => False, Prefix => "sdep");
                     Emit_Capture_To_Frame_Slot (Ctx, CS, Arr, "sdcf");
                     SD.Cap_Slot := CS;
                  end;
               end if;
               Store_Saved_Type_Disc (Ctx, Tree_Key (R), SD);
            end;
         end if;
         -- LRM 3.7.2(7) (c37215*, c37216a, c37217*): validate fixed & active variant component constraints!
         if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
            declare
               procedure Check_Active_CL (CList : TREE) is
                  VP : TREE;
                  procedure Check_Comp (CID : TREE; Var_Decl : TREE) is
                     pragma Unreferenced (Var_Decl);
                     Prev_CK : constant Unsigned_32 := Ctx.Cur_Comp_Key;
                  begin
                     Ctx.Cur_Comp_Key := Tree_Key (Canonical_Def (CID));
                     Emit_Type_Elab_Checks (Ctx, D (SM_OBJ_TYPE, CID), Depth + 1, Save_Allowed => False);
                     Ctx.Cur_Comp_Key := Prev_CK;
                  end Check_Comp;
                  procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp_Id => Check_Comp);
               begin
                  if Is_Void_Tree (CList) or else KIND (CList) /= DN_COMP_LIST then return; end if;
                  Walk_Comps (CList);
                  VP := D (AS_VARIANT_PART, CList);
                  if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART
                    and then not Is_Void_Tree (D (AS_VARIANT_S, VP))
                  then
                     declare
                        D_Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, VP))));
                        DK    : Unsigned_32 := Tree_Key (D_Def);
                     begin
                        if not Var_Maps.Contains (Ctx.Vars, DK) then
                           DK := Lookup_Record_Field_Key (Ctx, R, D_Def);
                           if not Var_Maps.Contains (Ctx.Vars, DK) and then D_Idx > 0 then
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
                                             if Cur_I <= U32_Vecs.Length (Disc_Keys) and then Sym_Name (Canonical_Def (ID_S)) = Target_Nm then
                                                DK := U32_Vecs.Element (Disc_Keys, Cur_I - 1);
                                             end if;
                                          end loop;
                                       end;
                                    end if;
                                 end loop;
                              end;
                           end if;
                        end if;
                        if Var_Maps.Contains (Ctx.Vars, DK) then
                           declare
                              DV_Info : constant Var_Info := Var_Maps.Element (Ctx.Vars, DK);
                              DV64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (DV_Info.Pir_Name), To_String (DV_Info.Pir_Type), DV_Info.Ada_Type);
                              procedure Handle_Var (C : Context; VCL : TREE) is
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
   end Elab_Check_Constrained_Record;

   procedure Elab_Check_Array
     (Ctx          : Context;
      R            : TREE;
      Depth        : Natural;
      Save_Allowed : Boolean)
   is
      BT : constant TREE := Subst_Base_Type (Ctx, R);
   begin
      if KIND (R) = DN_CONSTRAINED_ARRAY and then not Is_Void_Tree (BT) and then KIND (BT) = DN_ARRAY then
         declare
            RTI : constant Type_Info := Get_Type_Info (Ctx, R);
            BTI : constant Type_Info := Get_Type_Info (Ctx, BT);
            ND  : constant Natural := Min_Nat (RTI.NDims, BTI.NDims);
         begin
            for D_I in 1 .. ND loop
               if not Is_Void_Tree (RTI.Dims (D_I).Idx_Type) and then not Is_Void_Tree (BTI.Dims (D_I).Idx_Type) then
                  declare
                     F64, L64 : Unbounded_String;
                     BIT      : constant TREE := BTI.Dims (D_I).Idx_Type;
                     IT_Pre   : constant TREE := Subst_Resolve_Type (Ctx, RTI.Dims (D_I).Idx_Type);
                  begin
                     if Save_Allowed and then not Is_Void_Tree (IT_Pre) and then not Is_Named_Subtype_Node (Ctx, IT_Pre) then
                        U32_Str_Maps.Exclude (Ctx.Ext_Type_Range_Syms, Tree_Key (IT_Pre));
                     end if;
                     Emit_Index_Bounds (Ctx, RTI.Dims (D_I).Idx_Type, F64, L64);
                     if Save_Allowed and then not RTI.Dims (D_I).Is_Static
                       and then not Expr_Has_Unbound_Discr (Ctx, RTI.Dims (D_I).Idx_Type)
                     then
                        declare
                           IT_R         : constant TREE := Subst_Resolve_Type (Ctx, RTI.Dims (D_I).Idx_Type);
                           IT_K         : constant Unsigned_32 := Tree_Key (IT_R);
                           Is_Named_Sub : constant Boolean := Is_Named_Subtype_Node (Ctx, IT_R);
                           Arr_SN       : constant TREE := D (XD_SOURCE_NAME, R);
                           Exp_U        : Unbounded_String := Null_Unbounded_String;
                        begin
                           if not Is_Named_Sub and then Is_Named_Subtype_Node (Ctx, R)
                             and then Is_Library_Level (Arr_SN) and then not Is_Predefined_Region_Name (Arr_SN)
                           then
                              Exp_U := To_Unbounded_String ("@ada_sr__" & Qualified_Ada_Name (Arr_SN) & "__d" & Img (D_I));
                           end if;
                           if not Is_Named_Sub or else not Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Inst_Tagged_Key (IT_K, To_String (Ctx.Gen_Inst_Tag))) then
                              Save_Type_Range_Entry (Ctx, IT_K, To_String (F64), To_String (L64), "i64", 8, Export_Sym => To_String (Exp_U));
                           end if;
                        end;
                     end if;
                     Emit_Non_Null_Index_Check (Ctx, To_String (F64), To_String (L64), BIT);
                  end;
               end if;
            end loop;
         end;
      end if;
      pragma Unreferenced (Depth);
   end Elab_Check_Array;

   procedure Elab_Check_Scalar
     (Ctx                 : Context;
      R                   : TREE;
      Save_Allowed        : Boolean;
      Mark_Type           : TREE;
      Has_Real_Constraint : Boolean)
   is
      BT       : constant TREE := Subst_Base_Type (Ctx, R);
      Der      : constant TREE := D (SM_DERIVED, R);
      Der_R    : TREE := CONST_VOID;
      MT_R     : TREE := CONST_VOID;
      Parent_T : TREE := BT;
      Rng      : constant TREE := D (SM_RANGE, R);
   begin
      if not Is_Void_Tree (Der) then
         Der_R := Subst_Resolve_Type (Ctx, Der);
      end if;
      if not Is_Void_Tree (Mark_Type) then
         MT_R := Subst_Resolve_Type (Ctx, Mark_Type);
      end if;
      if not Is_Void_Tree (MT_R) and then (KIND (MT_R) = DN_INTEGER or else KIND (MT_R) = DN_ENUMERATION or else KIND (MT_R) = DN_FLOAT or else KIND (MT_R) = DN_FIXED) then
         Parent_T := MT_R;
      elsif not Is_Void_Tree (Der_R) and then (KIND (Der_R) = DN_INTEGER or else KIND (Der_R) = DN_ENUMERATION or else KIND (Der_R) = DN_FLOAT or else KIND (Der_R) = DN_FIXED) then
         Parent_T := Der_R;
      end if;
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

         -- Shared helper for saving a named or anonymous scalar range
         procedure Maybe_Save_Scalar_Range (Lo_R, Hi_R, PT_S : String; Al_S : Natural) is
            SN_R  : constant TREE := D (XD_SOURCE_NAME, R);
            Exp_U : Unbounded_String := Null_Unbounded_String;
            St_C  : Boolean := False;
            Lo_C, Hi_C : Integer_64 := 0;
         begin
            if not Save_Allowed or else not Has_Dynamic_Scalar_Range (R)
              or else Expr_Has_Unbound_Discr (Ctx, R)
            then
               return;
            end if;
            if Is_Named_Subtype_Node (Ctx, R)
              and then Is_Library_Level (SN_R) and then not Is_Predefined_Region_Name (SN_R)
            then
               Exp_U := To_Unbounded_String ("@ada_sr__" & Qualified_Ada_Name (SN_R));
            end if;
            if Length (Exp_U) = 0 and then (KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION) then
               Get_Discrete_Bounds_Ctx (Ctx, R, St_C, Lo_C, Hi_C);
               if St_C then
                  return;
               end if;
            end if;
            if (KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION) and then PT_S /= "i64" then
               declare
                  Is_U : constant Boolean := Is_Unsigned_Scalar (R, PT_S);
                  L64  : constant String := Emit_Int_Convert (Ctx, Lo_R, PT_S, "i64", Is_Unsigned => Is_U);
                  H64  : constant String := Emit_Int_Convert (Ctx, Hi_R, PT_S, "i64", Is_Unsigned => Is_U);
               begin
                  Save_Type_Range_Entry (Ctx, Tree_Key (R), L64, H64, "i64", 8, Export_Sym => To_String (Exp_U));
               end;
            else
               Save_Type_Range_Entry (Ctx, Tree_Key (R), Lo_R, Hi_R, PT_S, Al_S, Export_Sym => To_String (Exp_U));
            end if;
         end Maybe_Save_Scalar_Range;
      begin
      if not Is_Void_Tree (MT_R) and then not Is_Void_Tree (Parent_T) and then Parent_T /= R
        and then (KIND (R) = DN_FLOAT or else KIND (R) = DN_FIXED)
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
                  V1 : constant TREE := Safe_SM_Value (D (AS_EXP1, Rng));
                  V2 : constant TREE := Safe_SM_Value (D (AS_EXP2, Rng));
                  P1 : constant TREE := Safe_SM_Value (D (AS_EXP1, PRng));
                  P2 : constant TREE := Safe_SM_Value (D (AS_EXP2, PRng));
               begin
                  -- LRM 3.5(4): bounds must belong to the base type EVEN for a null range (Lo > Hi)!
                  if KIND (R) = DN_FLOAT then
                     declare
                        Lo   : constant IEEE_Float_64 := Eval_Float64 (V1);
                        Hi   : constant IEEE_Float_64 := Eval_Float64 (V2);
                        PLo  : constant IEEE_Float_64 := Eval_Float64 (P1);
                        PHi  : constant IEEE_Float_64 := Eval_Float64 (P2);
                        BMax : IEEE_Float_64 := F64_Max_Val;
                     begin
                        if Scalar_Bits (Subst_Base_Type (Ctx, R)) <= 32 then
                           BMax := F32_Max_Val;
                        end if;
                        if not (Lo = Lo) or else not (Hi = Hi)
                          or else abs (Lo) > BMax or else abs (Hi) > BMax
                        then
                           Emit_Always_Raise (Ctx, Prefix => "trfb_u");
                        end if;
                        if Lo <= Hi and then (Lo < PLo or else Hi > PHi) then
                           Emit_Always_Raise (Ctx, Prefix => "trf_u");
                        end if;
                     end;
                  elsif KIND (R) = DN_FIXED then
                     declare
                        TV1, TV2 : Integer_64;
                        O1, O2   : Boolean;
                        C_LH, C_LP, C_HP : Integer := 0;
                        Ok_LH, Ok_LP, Ok_HP : Boolean := False;
                     begin
                        Eval_Fixed_Ticks_Exact_Checked (V1, R, TV1, O1);
                        Eval_Fixed_Ticks_Exact_Checked (V2, R, TV2, O2, Allow_Upper_Bound_Clamp => True);
                        pragma Unreferenced (TV1, TV2);
                        if O1 or else O2 then
                           Emit_Always_Raise (Ctx, Prefix => "trxb_u");
                        end if;
                        -- Exact arbitrary-precision rational comparison avoids f64 53-bit ULP loss on 64-bit fixed types
                        Compare_Static_Real_Exact (V1, V2, C_LH, Ok_LH);
                        Compare_Static_Real_Exact (V1, P1, C_LP, Ok_LP);
                        Compare_Static_Real_Exact (V2, P2, C_HP, Ok_HP);
                        if Ok_LH and then Ok_LP and then Ok_HP then
                           if C_LH <= 0 and then (C_LP < 0 or else C_HP > 0) then
                              Emit_Always_Raise (Ctx, Prefix => "trf_u");
                           end if;
                        else
                           declare
                              Lo  : constant IEEE_Float_64 := Eval_Float64 (V1);
                              Hi  : constant IEEE_Float_64 := Eval_Float64 (V2);
                              PLo : constant IEEE_Float_64 := Eval_Float64 (P1);
                              PHi : constant IEEE_Float_64 := Eval_Float64 (P2);
                           begin
                              if Lo <= Hi and then (Lo < PLo or else Hi > PHi) then
                                 Emit_Always_Raise (Ctx, Prefix => "trf_u");
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
      -- DN_RANGE_ATTRIBUTE on scalar subtype (c35003a/b, c36204b/c, c36305a)
      if not Is_Void_Tree (Parent_T) and then Parent_T /= R
        and then (KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION)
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
               Maybe_Save_Scalar_Range (L64, H64, "i64", 8);
            end;
         end;
      elsif not Is_Void_Tree (Parent_T) and then Parent_T /= R
        and then not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE
        and then Rng /= D (SM_RANGE, Parent_T)
        and then ((KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION) or else not Real_Checked_Static)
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

            function Emit_Fixed_Range_Bound (Exp_N : TREE; Pfx : String; Is_Upper : Boolean) return Boolean is
               SV  : constant TREE := Safe_SM_Value (Exp_N);
               TV  : Integer_64;
               Ovf : Boolean;
            begin
               if Has_Static_Val (SV) then
                  Eval_Fixed_Ticks_Exact_Checked (SV, R, TV, Ovf, Allow_Upper_Bound_Clamp => Is_Upper);
                  if Ovf and then Ctx.Enable_Checks then
                     Emit_Always_Raise (Ctx, Prefix => Pfx & "_u");
                     return False;
                  end if;
                  declare
                     CR : constant String := Emit_Int_Const (Ctx, TV, PT, Pfx);
                  begin
                     if not Is_Upper then R1 := To_Unbounded_String (CR); else R2 := To_Unbounded_String (CR); end if;
                  end;
               else
                  declare
                     VR : constant String := Cg_Expr_Scalar.Emit_Fixed_Expr_To_Ticks (Ctx, Exp_N, R, PT, Parent_T);
                  begin
                     if not Is_Upper then R1 := To_Unbounded_String (VR); else R2 := To_Unbounded_String (VR); end if;
                  end;
               end if;
               return True;
            end Emit_Fixed_Range_Bound;
         begin
            if KIND (R) = DN_FIXED then
               if not Emit_Fixed_Range_Bound (D (AS_EXP1, Rng), "fxb1", Is_Upper => False) then
                  return;
               end if;
               if not Emit_Fixed_Range_Bound (D (AS_EXP2, Rng), "fxb2", Is_Upper => True) then
                  return;
               end if;
            else
               declare
                  E1 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP1, Rng), Parent_T);
                  E2 : constant Expr_Val := Emit_Expr (Ctx, D (AS_EXP2, Rng), Parent_T);
               begin
                  if (KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION) then
                     declare
                        P_Bits  : constant Natural := Int_Bits_Of_Pir (PT);
                        P_Uns   : constant Boolean := Is_Unsigned_Scalar (Parent_T, PT);
                        E1_PT   : constant String := To_String (E1.Pir_Type);
                        E2_PT   : constant String := To_String (E2.Pir_Type);
                        E1_B    : constant Natural := Int_Bits_Of_Pir (E1_PT);
                        E2_B    : constant Natural := Int_Bits_Of_Pir (E2_PT);
                        E1_U    : constant Boolean := Is_Unsigned_Scalar (E1.Ada_Type, E1_PT);
                        E2_U    : constant Boolean := Is_Unsigned_Scalar (E2.Ada_Type, E2_PT);
                        Fit_PT  : constant Boolean :=
                          not P_Uns and then P_Bits >= 8 and then P_Bits <= 64
                          and then E1_B > 0 and then E2_B > 0
                          and then (E1_B < P_Bits or else (E1_B = P_Bits and then not E1_U))
                          and then (E2_B < P_Bits or else (E2_B = P_Bits and then not E2_U));
                     begin
                        if Fit_PT then
                           -- Both bounds already fit losslessly in signed Parent_T's native PIR width!
                           R1      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (E1.Reg), E1_PT, PT, Is_Unsigned => E1_U));
                           R2      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (E2.Reg), E2_PT, PT, Is_Unsigned => E2_U));
                           Save_PT := To_Unbounded_String (PT);
                           Save_Al := PTI.Align;
                        else
                           -- Check discrete bounds in canonical signed i64 so out-of-range bounds never wrap!
                           R1      := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (E1.Reg), E1_PT, E1.Ada_Type));
                           R2      := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (E2.Reg), E2_PT, E2.Ada_Type));
                           Save_PT := To_Unbounded_String ("i64");
                           Save_Al := 8;
                        end if;
                     end;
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
               Emit_Range_Check (Ctx, To_String (R1), Cmp_PT, Parent_T, Force_Check => True);
               Emit_Range_Check (Ctx, To_String (R2), Cmp_PT, Parent_T, Force_Check => True);
               Emit_Term (Ctx.E, "jmp " & L_O);
               Emit_Label (Ctx.E, L_O);
               -- Save pre-evaluated bounds so subsequent range checks do NOT re-evaluate side effects (c32001a, c32107a)
               Maybe_Save_Scalar_Range (To_String (R1), To_String (R2), Cmp_PT, Save_Al);
            end;
         end;
      end if;
      end;
   end Elab_Check_Scalar;

   procedure Elab_Check_Record_Components
     (Ctx          : Context;
      R            : TREE;
      Depth        : Natural;
      Save_Allowed : Boolean := True)
   is
      DS : constant TREE := D (SM_DISCRIMINANT_S, R);
      CL : constant TREE := D (SM_COMP_LIST, R);
      Has_Discs : constant Boolean := not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS));

      procedure Pre_Eval_Expr (E : TREE; Tgt_T : TREE; Comp_K : Unsigned_32) is
         EK_Comp : Unsigned_32;
         NK_Raw  : Unsigned_32;
         Had_Raw : Boolean := False;
         Old_Raw : Saved_Expr_Info;
      begin
         if not Save_Allowed or else Is_Void_Tree (E) or else Has_Static_Val (Safe_SM_Value (E))
           or else Expr_Has_Unbound_Discr (Ctx, E)
         then
            return;
         end if;
         NK_Raw  := Tree_Key (E);
         EK_Comp := Inst_Tagged_Key (NK_Raw, To_String (Ctx.Gen_Inst_Tag) & "_c_" & Img (Long_Integer (Comp_K)));
         if Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, EK_Comp) then
            return;
         end if;
         -- A83-02-08: Temporarily hide any prior sibling component's raw Tree_Key(E) entry
         -- so Emit_Expr evaluates E freshly for this component identifier instead of reusing sibling's value!
         if Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, NK_Raw) then
            Had_Raw := True;
            Old_Raw := Saved_Expr_Maps.Element (Ctx.Saved_Expr_Vals, NK_Raw);
            Saved_Expr_Maps.Exclude (Ctx.Saved_Expr_Vals, NK_Raw);
         end if;
         declare
            Prev_CK : constant Unsigned_32 := Ctx.Cur_Comp_Key;
            EV      : Expr_Val;
            SE      : Saved_Expr_Info;
         begin
            Ctx.Cur_Comp_Key := Comp_K;
            EV := Emit_Expr (Ctx, E, Tgt_T);
            Ctx.Cur_Comp_Key := Prev_CK;
            if Had_Raw then
               Saved_Expr_Maps.Include (Ctx.Saved_Expr_Vals, NK_Raw, Old_Raw);
            end if;
            if EV.Kind = EK_Scalar then
               Save_Scalar_Slot (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), EV.Align, SE.Ptr_Reg, SE.Is_Global);
               SE.Pir_Type   := EV.Pir_Type;
               SE.Ada_Type   := EV.Ada_Type;
               SE.Align      := EV.Align;
               SE.Owner_Subp := Ctx.Cur_Subp_Key;
               Saved_Expr_Maps.Include (Ctx.Saved_Expr_Vals, EK_Comp, SE);
               if not Ctx.In_Gen_Body then
                  declare
                     EK_Raw : constant Unsigned_32 := Inst_Tagged_Key (NK_Raw, "_c_" & Img (Long_Integer (Comp_K)));
                  begin
                     if EK_Raw /= EK_Comp then
                        Saved_Expr_Maps.Include (Ctx.Saved_Expr_Vals, EK_Raw, SE);
                     end if;
                  end;
               end if;
               if not Saved_Expr_Maps.Contains (Ctx.Saved_Expr_Vals, NK_Raw) then
                  Saved_Expr_Maps.Include (Ctx.Saved_Expr_Vals, NK_Raw, SE);
               end if;
            end if;
         end;
      end Pre_Eval_Expr;

      procedure Pre_Eval_Comp_Type
        (CT_Raw      : TREE;
         Comp_K      : Unsigned_32;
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
                     Emit_Type_Elab_Checks (Ctx, CT, Depth + 1, Save_Allowed => Save_Allowed, Mark_Type => Comp_Mark, Has_Real_Constraint => Comp_Real_C);
                  else
                     -- LRM 3.7.2(5) (c37213a..d): evaluate non-discriminant exprs NOW, defer range check until record is constrained!
                     declare
                        CL2 : SEQ_TYPE := LIST (CS);
                        CE  : TREE;
                     begin
                        while not IS_EMPTY (CL2) loop
                           POP (CL2, CE);
                           Pre_Eval_Expr (CE, CONST_VOID, Comp_K);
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
                     Emit_Type_Elab_Checks (Ctx, CT, Depth + 1, Save_Allowed => Save_Allowed, Mark_Type => Comp_Mark, Has_Real_Constraint => Comp_Real_C);
                  else
                     declare
                        IL : SEQ_TYPE := LIST (IS_N);
                        IT : TREE;
                     begin
                        while not IS_EMPTY (IL) loop
                           POP (IL, IT);
                           declare
                              RI  : constant TREE := Subst_Resolve_Type (Ctx, IT);
                              Rng : TREE := CONST_VOID;
                           begin
                              if not Is_Void_Tree (RI) and then (KIND (RI) = DN_INTEGER or else KIND (RI) = DN_ENUMERATION) then
                                 Rng := D (SM_RANGE, RI);
                              end if;
                              if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                                 Pre_Eval_Expr (D (AS_EXP1, Rng), CONST_VOID, Comp_K);
                                 Pre_Eval_Expr (D (AS_EXP2, Rng), CONST_VOID, Comp_K);
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end if;
            end;
         elsif KIND (CT) = DN_CONSTRAINED_ACCESS then
            Pre_Eval_Comp_Type (D (SM_DESIG_TYPE, CT), Comp_K, Comp_Mark, Comp_Real_C);
         elsif not Has_Discs or else (KIND (CT) = DN_INTEGER or else KIND (CT) = DN_ENUMERATION or else KIND (CT) = DN_FLOAT or else KIND (CT) = DN_FIXED) then
            Emit_Type_Elab_Checks (Ctx, CT, Depth + 1, Save_Allowed => Save_Allowed, Mark_Type => Comp_Mark, Has_Real_Constraint => Comp_Real_C);
         end if;
      end Pre_Eval_Comp_Type;

      procedure Walk_CL (CList : TREE) is
         VP : TREE;

         procedure Visit_Comp (CID : TREE; It : TREE) is
            TD_C  : constant TREE := D (AS_TYPE_DEF, It);
            CMark : TREE := CONST_VOID;
            CReal : constant Boolean :=
              not Is_Void_Tree (TD_C) and then KIND (TD_C) = DN_SUBTYPE_INDICATION
              and then not Is_Void_Tree (D (AS_CONSTRAINT, TD_C))
              and then (KIND (D (AS_CONSTRAINT, TD_C)) = DN_FLOAT_CONSTRAINT or else KIND (D (AS_CONSTRAINT, TD_C)) = DN_FIXED_CONSTRAINT);
            CT_W  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, CID));
            CID_K : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
            Tag_C : constant String := To_String (Ctx.Gen_Inst_Tag);
            CK_T  : constant Unsigned_32 := Inst_Tagged_Key (CID_K, Tag_C);

            procedure Save_Comp_Constraint
              (T_Check             : TREE;
               Dim_Suffix          : String;
               Save_Dim1_Var_Range : Boolean)
            is
               T_K : constant Unsigned_32 := Inst_Tagged_Key (Tree_Key (T_Check), Tag_C);
            begin
               if Saved_Disc_Maps.Contains (Ctx.Saved_Type_Discs, T_K) then
                  Saved_Disc_Maps.Include (Ctx.Saved_Type_Discs, CK_T, Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, T_K));
                  Saved_Disc_Maps.Include (Ctx.Saved_Var_Discs, CK_T, Saved_Disc_Maps.Element (Ctx.Saved_Type_Discs, T_K));
               elsif Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, T_K) then
                  Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, CK_T, Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, T_K));
                  Saved_Range_Maps.Include (Ctx.Saved_Var_Ranges, CK_T, Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, T_K));
               elsif KIND (T_Check) = DN_CONSTRAINED_ARRAY then
                  declare
                     TI_A : constant Type_Info := Get_Type_Info (Ctx, T_Check);
                  begin
                     for D_I in 1 .. Min_Nat (TI_A.NDims, Max_Array_Dims) loop
                        if not Is_Void_Tree (TI_A.Dims (D_I).Idx_Type) then
                           declare
                              IK : constant Unsigned_32 :=
                                Inst_Tagged_Key (Tree_Key (Subst_Resolve_Type (Ctx, TI_A.Dims (D_I).Idx_Type)), Tag_C);
                           begin
                              if Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, IK) then
                                 if D_I = 1 then
                                    Saved_Range_Maps.Include (Ctx.Saved_Type_Ranges, CK_T, Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, IK));
                                    if Save_Dim1_Var_Range then
                                       Saved_Range_Maps.Include (Ctx.Saved_Var_Ranges, CK_T, Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, IK));
                                    end if;
                                 end if;
                                 Saved_Range_Maps.Include (Ctx.Saved_Var_Acc_Ranges, Inst_Tagged_Key (CID_K, Tag_C & Dim_Suffix & Img (D_I)),
                                    Saved_Range_Maps.Element (Ctx.Saved_Type_Ranges, IK));
                              end if;
                           end;
                        end if;
                     end loop;
                  end;
               end if;
            end Save_Comp_Constraint;
         begin
            if not Is_Void_Tree (TD_C) and then KIND (TD_C) = DN_SUBTYPE_INDICATION
              and then not Is_Void_Tree (D (AS_NAME, TD_C))
              and then not Is_Void_Tree (Get_Name_Defn (D (AS_NAME, TD_C)))
              and then KIND (Get_Name_Defn (D (AS_NAME, TD_C))) in CLASS_TYPE_NAME
            then
               CMark := D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, TD_C)));
            end if;
            if not Is_Void_Tree (CT_W) and then CT_W /= Subst_Resolve_Type (Ctx, CMark) and then Save_Allowed then
               Exclude_Type_Constraints (Ctx, CT_W, Anon_Only => True);
            end if;
            Pre_Eval_Comp_Type (D (SM_OBJ_TYPE, CID), CID_K, CMark, CReal);
            -- Save per-component bounds/discriminants under CK_T so multi-component decls (c37003a, LRM 3.7(2)) keep distinct slots!
            if Save_Allowed and then not Is_Void_Tree (CT_W) then
               if KIND (CT_W) = DN_CONSTRAINED_ACCESS then
                  declare
                     DT_W : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DESIG_TYPE, CT_W));
                  begin
                     if not Is_Void_Tree (DT_W) then
                        Save_Comp_Constraint (DT_W, "_vd", Save_Dim1_Var_Range => False);
                     end if;
                  end;
               else
                  Save_Comp_Constraint (CT_W, "_cd", Save_Dim1_Var_Range => True);
               end if;
            end if;
         end Visit_Comp;
         procedure Walk_Comps is new For_Each_Comp_Decl (On_Comp_Id => Visit_Comp);
      begin
         if Is_Void_Tree (CList) or else KIND (CList) /= DN_COMP_LIST then return; end if;
         Walk_Comps (CList);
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
   end Elab_Check_Record_Components;

   procedure Emit_Type_Elab_Checks
     (Ctx                 : Context;
      T                   : TREE;
      Depth               : Natural := 0;
      Save_Allowed        : Boolean := True;
      Mark_Type           : TREE := CONST_VOID;
      Has_Real_Constraint : Boolean := False)
   is
      R          : constant TREE := Subst_Resolve_Type (Ctx, T);
      Was_Active : Boolean := False;
   begin
      if Is_Void_Tree (R) or else Depth > 8 then
         return;
      end if;
      Was_Active := U32_Sets.Contains (Ctx.Elab_Active_Types, Tree_Key (R));
      U32_Sets.Include (Ctx.Elab_Active_Types, Tree_Key (R));
      case KIND (R) is
         when DN_CONSTRAINED_RECORD =>
            Elab_Check_Constrained_Record (Ctx, R, Depth, Save_Allowed);
         when DN_ARRAY | DN_CONSTRAINED_ARRAY =>
            Elab_Check_Array (Ctx, R, Depth, Save_Allowed);
         when DN_INTEGER | DN_ENUMERATION | DN_FLOAT | DN_FIXED =>
            Elab_Check_Scalar (Ctx, R, Save_Allowed, Mark_Type, Has_Real_Constraint);
         when DN_ACCESS =>
            null;
         when DN_CONSTRAINED_ACCESS =>
            Emit_Type_Elab_Checks (Ctx, D (SM_DESIG_TYPE, R), Depth + 1, Save_Allowed => Save_Allowed,
              Mark_Type => Mark_Type, Has_Real_Constraint => Has_Real_Constraint);
         when DN_RECORD =>
            -- Derived record types inherit already-elaborated parent component subtypes (RM 3.4(6), c37213b/d/f/h).
            if Is_Void_Tree (D (SM_DERIVED, R)) then
               Elab_Check_Record_Components (Ctx, R, Depth, Save_Allowed => Save_Allowed);
            end if;
         when others =>
            null;
      end case;
      if not Was_Active then
         U32_Sets.Exclude (Ctx.Elab_Active_Types, Tree_Key (R));
      end if;
   end Emit_Type_Elab_Checks;

   function Emit_Actual_Constrained (Ctx : Context; Act : TREE) return String is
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
                     if not Is_Void_Tree (Def) and then (KIND (Def) /= DN_COMPONENT_ID and then KIND (Def) /= DN_DISCRIMINANT_ID) then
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
                     if not Is_Void_Tree (Def) and then (KIND (Def) = DN_CONSTANT_ID or else KIND (Def) = DN_IN_ID) then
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
      while not Is_Void_Tree (N) and then (KIND (N) = DN_PARENTHESIZED or else KIND (N) = DN_CONVERSION) loop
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
                    and then (KIND (Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_DESIGNATOR, N))))) /= DN_COMPONENT_ID and then KIND (Canonical_Def (Subst_Tree (Ctx,
                       Get_Name_Defn (D (AS_DESIGNATOR,
                       N))))) /= DN_DISCRIMINANT_ID))
         then
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (N)));
            begin
               if not Is_Void_Tree (Def) and then Var_Maps.Contains (Ctx.Vars, Tree_Key (Def)) then
                  declare
                     VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, Tree_Key (Def));
                  begin
                     if VI.Owner_Subp = Ctx.Cur_Subp_Key and then Length (VI.Constrained_Reg) > 0 then
                        return To_String (VI.Constrained_Reg);
                     elsif Length (VI.Con_Global) > 0 then
                        declare
                           GA : constant String := Emit_Sym_Addr (Ctx, To_String (VI.Con_Global), VI.Is_Display_Sym, "cga");
                           GV : constant String := Next_Reg (Ctx.E, "cgv");
                        begin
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
                                 Emit_Inst (Ctx.E, CP & " = load.ptr " & FP & ", align " & Al_Ptr (Ctx));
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
                           CSym    : constant String := "@ada_rnc__" & Qualified_Ada_Name (Def);
                           Is_Disp : constant Boolean := not Is_Library_Level (Def);
                           CA      : Unbounded_String;
                           CV      : constant String := Next_Reg (Ctx.E, "ercv");
                        begin
                           Add_Global_Decl (Ctx.E, CSym, Format_Extern_Data (CSym, "i8", 1));
                           CA := To_Unbounded_String (Emit_Sym_Addr (Ctx, CSym, Is_Disp, "erca"));
                           Emit_Inst (Ctx.E, CV & " = load.i8 " & To_String (CA) & ", align 1");
                           return CV;
                        end;
                     end if;
                  end;
               elsif not Is_Void_Tree (Def) and then (KIND (Def) = DN_OUT_ID or else KIND (Def) = DN_IN_OUT_ID) then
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
                           CA   : Unbounded_String;
                           CV   : constant String := Next_Reg (Ctx.E, "epcv");
                        begin
                           Add_Global_Decl (Ctx.E, CSym, Format_Extern_Data (CSym, "i8", 1));
                           CA := To_Unbounded_String (Emit_Sym_Addr (Ctx, CSym, True, "epca"));
                           Emit_Inst (Ctx.E, CV & " = load.i8 " & To_String (CA) & ", align 1");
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
                        VTS : TREE := CONST_VOID;
                     begin
                        if Var_Maps.Contains (Ctx.Vars, Tree_Key (Def)) then
                           VTS := Subst_Resolve_Type (Ctx, Var_Maps.Element (Ctx.Vars, Tree_Key (Def)).Ada_Type);
                        end if;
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
         elsif (KIND (N) = DN_ALL or else KIND (N) = DN_FUNCTION_CALL or else KIND (N) = DN_NULLARY_CALL or else KIND (N) = DN_AGGREGATE or else KIND (N) = DN_QUALIFIED) then
            Con := True;
         elsif (KIND (N) = DN_SELECTED or else KIND (N) = DN_INDEXED or else KIND (N) = DN_SLICE) then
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
         Emit_Inst (Ctx.E, R & " = const.i8 " & A83_Strings.Sel_Str (Con, "1", "0"));
         return R;
      end;
   end Emit_Actual_Constrained;

end Cg_Expr_Checks;
