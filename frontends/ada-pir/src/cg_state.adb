-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with Ada_Sym_Util;
with DIANAMAN; use DIANAMAN;
with DIANATTR; use DIANATTR;
with Diana_Util; use Diana_Util;
with Pir_Emit; use Pir_Emit;

package body Cg_State is

   function Safe_Exp_Type
     (Ctx             : Context;
      N               : TREE;
      Exclude_Name_Op : Boolean := False) return TREE
   is
   begin
      if not Is_Void_Tree (N) and then KIND (N) in CLASS_EXP then
         if Exclude_Name_Op
           and then (KIND (N) = DN_USED_NAME_ID or else KIND (N) = DN_USED_OP)
         then
            return CONST_VOID;
         end if;
         return Subst_Tree (Ctx, D (SM_EXP_TYPE, N));
      end if;
      return CONST_VOID;
   end Safe_Exp_Type;

   function Hash_U32 (K : Unsigned_32) return Natural is
   begin
      return A83_Bits.U32_Hash (K);
   end Hash_U32;

   function Hash_U64 (K : Unsigned_64) return Natural is
   begin
      return A83_Bits.U64_Hash (K);
   end Hash_U64;

   function Gen_Env_Key (Tag : String; Key : Unsigned_32) return Unsigned_64 is
      H : constant Unsigned_64 :=
        Ada_Sym_Util.FNV1a_64 (Tag & Character'Val (0) & Unsigned_32'Image (Key));
   begin
      if H = U64_Zero then
         return U64_One;
      else
         return H;
      end if;
   end Gen_Env_Key;

   function Inst_Tagged_Key (Key : Unsigned_32; Tag : String) return Unsigned_32 is
      H64 : Unsigned_64;
      H   : Unsigned_32;
   begin
      if Tag'Length = 0 then
         return Key;
      end if;
      H64 := Gen_Env_Key (Tag, Key);
      H   := U32_Xor (H64.Lo, H64.Hi);
      if H = 0 then
         return 1;
      else
         return H;
      end if;
   end Inst_Tagged_Key;

   function Align_Up (Val, Al : Natural) return Natural is
   begin
      if Al <= 1 then
         return Val;
      end if;
      return ((Val + Al - 1) / Al) * Al;
   end Align_Up;

   function Has_Pfx_CI (S : String; Pfx : String) return Boolean is
   begin
      if S'Length < Pfx'Length then
         return False;
      end if;
      for K in Natural range 0 .. Pfx'Length - 1 loop
         declare
            C1 : Character := S (S'First + K);
            C2 : Character := Pfx (Pfx'First + K);
         begin
            if C1 >= 'A' and then C1 <= 'Z' then
               C1 := Character'Val (Character'Pos (C1) + 32);
            end if;
            if C2 >= 'A' and then C2 <= 'Z' then
               C2 := Character'Val (Character'Pos (C2) + 32);
            end if;
            if C1 /= C2 then
               return False;
            end if;
         end;
      end loop;
      return True;
   end Has_Pfx_CI;

   procedure Init_Context
     (Ctx           : in out Context;
      Target_Triple : String;
      Enable_Checks : Boolean;
      Emit_Main     : Boolean;
      Emit_Debug    : Boolean := False;
      Source_File   : String := "";
      Ptr_Bytes     : Natural := 0;
      Ptr_Align     : Natural := 0)
   is
      PB      : Natural := 8;
      PA      : Natural := 8;
      Is_I386 : constant Boolean :=
        Has_Pfx_CI (Target_Triple, "i386")
        or else Has_Pfx_CI (Target_Triple, "i486")
        or else Has_Pfx_CI (Target_Triple, "i586")
        or else Has_Pfx_CI (Target_Triple, "i686");
   begin
      if Ctx = null then
         Ctx := new Context_Rec;
      end if;
      if Has_Pfx_CI (Target_Triple, "avr") then
         PB := 2;
         PA := 1;
      elsif Has_Pfx_CI (Target_Triple, "msp430")
        or else Has_Pfx_CI (Target_Triple, "pic18")
        or else Has_Pfx_CI (Target_Triple, "pic16")
        or else Has_Pfx_CI (Target_Triple, "i8051")
        or else Has_Pfx_CI (Target_Triple, "z80")
        or else Has_Pfx_CI (Target_Triple, "stm8")
        or else Has_Pfx_CI (Target_Triple, "mos65")
        or else Has_Pfx_CI (Target_Triple, "i8086")
        or else Has_Pfx_CI (Target_Triple, "pic24")
        or else Has_Pfx_CI (Target_Triple, "dspic")
      then
         PB := 2;
         PA := 2;
      elsif Is_I386
        or else Has_Pfx_CI (Target_Triple, "armv")
        or else Has_Pfx_CI (Target_Triple, "arm-")
        or else Has_Pfx_CI (Target_Triple, "thumb")
        or else Has_Pfx_CI (Target_Triple, "riscv32")
        or else Has_Pfx_CI (Target_Triple, "powerpc-")
        or else Has_Pfx_CI (Target_Triple, "sparc-")
        or else Has_Pfx_CI (Target_Triple, "mips-")
        or else Has_Pfx_CI (Target_Triple, "mipsel")
        or else Has_Pfx_CI (Target_Triple, "m68k")
        or else Has_Pfx_CI (Target_Triple, "xtensa")
        or else Has_Pfx_CI (Target_Triple, "wasm32")
      then
         PB := 4;
         PA := 4;
      end if;
      if Ptr_Bytes > 0 then
         PB := Ptr_Bytes;
      end if;
      if Ptr_Align > 0 then
         PA := Ptr_Align;
      end if;
      Ctx.Ptr_Bytes := PB;
      Ctx.Ptr_Align := PA;
      Ctx.Is_Big_Endian :=
        (Has_Pfx_CI (Target_Triple, "powerpc") and then not Has_Pfx_CI (Target_Triple, "powerpc64le"))
        or else (Has_Pfx_CI (Target_Triple, "ppc") and then not Has_Pfx_CI (Target_Triple, "ppc64le"))
        or else Has_Pfx_CI (Target_Triple, "sparc")
        or else Has_Pfx_CI (Target_Triple, "s390x")
        or else Has_Pfx_CI (Target_Triple, "m68k")
        or else (Has_Pfx_CI (Target_Triple, "mips")
                 and then not Has_Pfx_CI (Target_Triple, "mipsel")
                 and then not Has_Pfx_CI (Target_Triple, "mips64el"))
        or else Has_Pfx_CI (Target_Triple, "stm8");
      Ctx.Has_Hw_Fma :=
        Has_Pfx_CI (Target_Triple, "aarch64")
        or else Has_Pfx_CI (Target_Triple, "arm64")
        or else Has_Pfx_CI (Target_Triple, "riscv64");
      if PA <= 1 then
         Ctx.Max_Scalar_Align := 1;
      elsif PB <= 2 then
         Ctx.Max_Scalar_Align := 2;
      elsif Is_I386 then
         Ctx.Max_Scalar_Align := 4;
      else
         Ctx.Max_Scalar_Align := 8;
      end if;

      Pir_Emit.Init (Ctx.E, Target_Triple);
      Ctx.Enable_Checks := Enable_Checks;
      Ctx.Emit_Main     := Emit_Main;
      Ctx.Emit_Debug    := Emit_Debug;
      Ctx.Dbg_Counter   := 0;
      Ctx.Cur_Dbg_Scope := Null_Unbounded_String;
      if Emit_Debug then
         Pir_Emit.Add_File_Decl
           (Ctx.E, 0, A83_Strings.Sel_Str (Source_File'Length > 0, Source_File, "<ada>"));
         Pir_Emit.Add_Dbg_Decl
           (Ctx.E, "!cu0",
            ".dbg_cu !cu0, producer=""ada-pir 1.0"", lang=""ada83"", dir=""."", opt=0");
      end if;
   end Init_Context;

   function Target_Ptr_Bytes (Ctx : Context) return Natural is
   begin
      return Max_Nat (1, Ctx.Ptr_Bytes);
   end Target_Ptr_Bytes;

   function Target_Ptr_Align (Ctx : Context) return Natural is
   begin
      return Max_Nat (1, Ctx.Ptr_Align);
   end Target_Ptr_Align;

   function Target_Is_Big_Endian (Ctx : Context) return Boolean is
   begin
      return Ctx.Is_Big_Endian;
   end Target_Is_Big_Endian;

   function Array_Stack_Buf_Limit (Ctx : Context) return Natural is
   begin
      if Target_Ptr_Bytes (Ctx) <= 2 then
         return 64;
      end if;
      return 256;
   end Array_Stack_Buf_Limit;

   function Small_Packed_Word_Bytes (Ctx : Context; TI : Type_Info) return Natural is
      WB   : constant Natural := Target_Ptr_Bytes (Ctx);
      SLen : Integer_64;
      B    : Integer_64;
   begin
      if not TI.Is_Bit_Packed or else Ctx.Is_Big_Endian
        or else TI.Kind /= TK_Constrained_Array or else TI.Is_Dynamic
        or else TI.NDims /= 1 or else not TI.Dims (1).Is_Static
      then
         return 0;
      end if;
      if TI.Dims (1).Last < TI.Dims (1).First then
         return 0;
      end if;
      SLen := TI.Dims (1).Last - TI.Dims (1).First + 1;
      if SLen <= 0 or else SLen > 64 then
         return 0;
      end if;
      B := (SLen + 7) / 8;
      if B = 1 or else (B = 2 and then WB >= 2)
        or else (B = 4 and then WB >= 4)
        or else (B = 8 and then WB >= 8)
      then
         return Natural (B);
      end if;
      return 0;
   end Small_Packed_Word_Bytes;

   function Has_Inline_Attr (ID : TREE) return Boolean is
      Can : TREE;
   begin
      if Is_Void_Tree (ID) then
         return False;
      end if;
      if (KIND (ID) = DN_PROCEDURE_ID or else KIND (ID) = DN_FUNCTION_ID
          or else KIND (ID) = DN_OPERATOR_ID or else KIND (ID) = DN_GENERIC_ID)
        and then DB (SM_IS_INLINE, ID)
      then
         return True;
      end if;
      Can := Canonical_Def (ID);
      if not Is_Void_Tree (Can) and then Can /= ID
        and then (KIND (Can) = DN_PROCEDURE_ID or else KIND (Can) = DN_FUNCTION_ID
                  or else KIND (Can) = DN_OPERATOR_ID or else KIND (Can) = DN_GENERIC_ID)
        and then DB (SM_IS_INLINE, Can)
      then
         return True;
      end if;
      return False;
   end Has_Inline_Attr;

   function Target_Scalar_Align (Ctx : Context; Nat_Bytes : Natural) return Natural is
   begin
      return Min_Nat (Max_Nat (1, Nat_Bytes), Max_Nat (1, Ctx.Max_Scalar_Align));
   end Target_Scalar_Align;

   function Target_Align_For_Type (Ctx : Context; Pir_Type : String) return Natural is
   begin
      if Pir_Type = "ptr" then
         return Target_Ptr_Align (Ctx);
      elsif Pir_Type = "i8" then
         return 1;
      elsif Pir_Type = "i16" or else Pir_Type = "f16" then
         return Target_Scalar_Align (Ctx, 2);
      elsif Pir_Type = "i32" or else Pir_Type = "f32" then
         return Target_Scalar_Align (Ctx, 4);
      else
         return Target_Scalar_Align (Ctx, 8);
      end if;
   end Target_Align_For_Type;

   function Target_Arr_Desc_Size (Ctx : Context) return Natural is
   begin
      return Align_Up (Target_Ptr_Bytes (Ctx), Target_Scalar_Align (Ctx, 8))
        + (2 * Max_Array_Dims + 1) * 8;
   end Target_Arr_Desc_Size;

   function Target_Arr_Desc_Size_ND (Ctx : Context; NDims : Natural) return Natural is
      ND : constant Natural := Max_Nat (1, Min_Nat (NDims, Max_Array_Dims));
   begin
      return Align_Up (Target_Ptr_Bytes (Ctx), Target_Scalar_Align (Ctx, 8))
        + 2 * ND * 8;
   end Target_Arr_Desc_Size_ND;

   function Target_Arr_Desc_Align (Ctx : Context) return Natural is
   begin
      return Max_Nat (Target_Ptr_Align (Ctx), Target_Scalar_Align (Ctx, 8));
   end Target_Arr_Desc_Align;

   procedure Try_Parse_I64_Lit
     (S   : String;
      Val : out Integer_64;
      Ok  : out Boolean)
   is
      Neg : Boolean := False;
      Idx : Positive;
      Acc : Integer_64 := 0;
   begin
      Val := 0;
      Ok  := False;
      if S'Length = 0 then
         return;
      end if;
      Idx := S'First;
      if S (Idx) = '-' then
         Neg := True;
         if Idx = S'Last then
            return;
         end if;
         Idx := Idx + 1;
      end if;
      for I in Idx .. S'Last loop
         if S (I) < '0' or else S (I) > '9' then
            return;
         end if;
         declare
            D : constant Integer_64 := Integer_64 (Character'Pos (S (I)) - Character'Pos ('0'));
         begin
            if Neg then
               if Acc < (Integer_64'First + D) / 10 then
                  return;
               end if;
               Acc := Acc * 10 - D;
            else
               if Acc > (Integer_64'Last - D) / 10 then
                  return;
               end if;
               Acc := Acc * 10 + D;
            end if;
         end;
      end loop;
      Val := Acc;
      Ok  := True;
   end Try_Parse_I64_Lit;

   function Al_Ptr (Ctx : Context) return String is
   begin
      return Img (Target_Ptr_Align (Ctx));
   end Al_Ptr;

   function Al_I64 (Ctx : Context) return String is
   begin
      return Img (Target_Scalar_Align (Ctx, 8));
   end Al_I64;

   function Al_I32 (Ctx : Context) return String is
   begin
      return Img (Target_Scalar_Align (Ctx, 4));
   end Al_I32;

   function Al_Arr_Desc (Ctx : Context) return String is
   begin
      return Img (Target_Arr_Desc_Align (Ctx));
   end Al_Arr_Desc;

   function Subst_Tree (Ctx : Context; T : TREE) return TREE is
      Cur : TREE := T;
   begin
      if Is_Void_Tree (Cur) or else (Tree_Maps.Is_Empty (Ctx.Generic_Subst) and then Tree_Maps.Is_Empty (Ctx.Param_Alias)) then
         return Cur;
      end if;
      for Step in 1 .. 8 loop
         declare
            K : constant Unsigned_32 := Tree_Key (Cur);
         begin
            if Tree_Maps.Contains (Ctx.Param_Alias, K) then
               Cur := Tree_Maps.Element (Ctx.Param_Alias, K);
            elsif Tree_Maps.Contains (Ctx.Generic_Subst, K) then
               Cur := Tree_Maps.Element (Ctx.Generic_Subst, K);
            else
               exit;
            end if;
         end;
      end loop;
      return Cur;
   end Subst_Tree;

   function Subst_Resolve_Type_Rec (Ctx : Context; T : TREE; Depth : Natural) return TREE is
      Cur : TREE := T;
      Nxt : TREE;
   begin
      if Is_Void_Tree (Cur) then
         return CONST_VOID;
      end if;
      if Depth > 16 then
         return Resolve_Type_Spec (Cur);
      end if;
      for Step in 1 .. 16 loop
         Nxt := Resolve_Type_Spec (Subst_Tree (Ctx, Cur));
         if Is_Void_Tree (Nxt) then
            return CONST_VOID;
         end if;
         if Nxt = Cur then
            if (KIND (Cur) = DN_INTEGER or else KIND (Cur) = DN_ENUMERATION or else KIND (Cur) = DN_FLOAT or else KIND (Cur) = DN_FIXED or else KIND (Cur) = DN_RECORD
              or else KIND (Cur) = DN_PRIVATE
              or else KIND (Cur) = DN_L_PRIVATE or else KIND (Cur) = DN_ARRAY or else KIND (Cur) = DN_ACCESS) then
               declare
                  Der : TREE := D (SM_DERIVED, Cur);
               begin
                  -- For derived scalar first subtypes, SM_DERIVED lives on SM_BASE_TYPE (C3)
                  if Is_Void_Tree (Der) and then (KIND (Cur) = DN_INTEGER or else KIND (Cur) = DN_FLOAT or else KIND (Cur) = DN_FIXED) then
                     declare
                        BT_C : constant TREE := Base_Type_Spec (Cur);
                     begin
                        if not Is_Void_Tree (BT_C) and then BT_C /= Cur and then KIND (BT_C) = KIND (Cur) then
                           Der := D (SM_DERIVED, BT_C);
                        end if;
                     end;
                  end if;
                  if not Is_Void_Tree (Der) then
                     declare
                        RDer : constant TREE := Resolve_Type_Spec (Der);
                        SDer : constant TREE := Subst_Resolve_Type_Rec (Ctx, Der, Depth + 1);
                     begin
                        if not Is_Void_Tree (SDer) and then SDer /= Cur then
                           if SDer /= RDer then
                              if KIND (Cur) = DN_ENUMERATION
                                and then (Is_Void_Tree (D (SM_LITERAL_S, Cur)) or else IS_EMPTY (LIST (D (SM_LITERAL_S, Cur))))
                              then
                                 Cur := SDer;
                                 goto Continue_Loop;
                              elsif KIND (Cur) = DN_ARRAY then
                                 Cur := SDer;
                                 goto Continue_Loop;
                              elsif (KIND (Cur) = DN_INTEGER or else KIND (Cur) = DN_FLOAT or else KIND (Cur) = DN_FIXED)
                                and then (Is_Void_Tree (D (SM_RANGE, Cur))
                                          or else D (SM_RANGE, Cur) = D (SM_RANGE, Der))
                                and then (KIND (Cur) = DN_INTEGER
                                          or else Is_Void_Tree (D (SM_ACCURACY, Cur))
                                          or else D (SM_ACCURACY, Cur) = D (SM_ACCURACY, Der))
                                and then (KIND (Cur) /= DN_FIXED
                                          or else Is_Void_Tree (D (CD_IMPL_SMALL, Cur))
                                          or else D (CD_IMPL_SMALL, Cur) = D (CD_IMPL_SMALL, Der))
                              then
                                 Cur := SDer;
                                 goto Continue_Loop;
                              elsif (KIND (Cur) = DN_PRIVATE or else KIND (Cur) = DN_L_PRIVATE or else KIND (Cur) = DN_RECORD or else KIND (Cur) = DN_ACCESS)
                                and then KIND (Resolve_Type_Spec (SDer)) /= KIND (Cur)
                              then
                                 Cur := SDer;
                                 goto Continue_Loop;
                              end if;
                           elsif (KIND (Cur) = DN_INTEGER or else KIND (Cur) = DN_FLOAT or else KIND (Cur) = DN_FIXED)
                             and then Is_Void_Tree (D (SM_RANGE, Cur))
                             and then (KIND (Cur) = DN_INTEGER or else Is_Void_Tree (D (SM_ACCURACY, Cur)))
                             and then (KIND (Cur) /= DN_FIXED or else Is_Void_Tree (D (CD_IMPL_SMALL, Cur)))
                           then
                              -- Unconstrained derived scalar whose template/instantiated node still lacks
                              -- bounds/accuracy/small (e.g. derived from generic formal scalar): inherit SDer (C3)
                              Cur := SDer;
                              goto Continue_Loop;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
            exit;
         end if;
         Cur := Nxt;
         <<Continue_Loop>>
         null;
      end loop;
      return Cur;
   end Subst_Resolve_Type_Rec;

   function Subst_Resolve_Type (Ctx : Context; T : TREE) return TREE is
   begin
      return Subst_Resolve_Type_Rec (Ctx, T, 0);
   end Subst_Resolve_Type;

   function Walk_Base_Type
     (Ctx            : Context;
      T              : TREE;
      Follow_Derived : Boolean := False) return TREE
   is
      Cur : TREE := Subst_Resolve_Type (Ctx, T);
      B   : TREE;
   begin
      if Is_Void_Tree (Cur) then
         return CONST_VOID;
      end if;
      for Step in 1 .. 16 loop
         B := Base_Type_Spec (Cur);
         exit when Is_Void_Tree (B);
         B := Subst_Resolve_Type (Ctx, B);
         exit when Is_Void_Tree (B);
         if B = Cur then
            if Follow_Derived
              and then (KIND (Cur) = DN_ENUMERATION or else KIND (Cur) = DN_PRIVATE or else KIND (Cur) = DN_L_PRIVATE)
              and then not Is_Void_Tree (D (SM_DERIVED, Cur))
            then
               declare
                  Der : constant TREE := Subst_Resolve_Type (Ctx, D (SM_DERIVED, Cur));
               begin
                  if not Is_Void_Tree (Der) and then Der /= Cur then
                     Cur := Der;
                     goto Next_Step;
                  end if;
               end;
            end if;
            exit;
         end if;
         Cur := B;
         <<Next_Step>>
         null;
      end loop;
      return Cur;
   end Walk_Base_Type;

   function Base_Of_Type (Ctx : Context; T : TREE) return TREE is
   begin
      return Walk_Base_Type (Ctx, T, Follow_Derived => False);
   end Base_Of_Type;

   function Subst_Base_Type (Ctx : Context; T : TREE) return TREE is
   begin
      return Walk_Base_Type (Ctx, T, Follow_Derived => True);
   end Subst_Base_Type;

   function Has_Saved_Type_Range (Ctx : Context; T : TREE) return Boolean is
      K : Unsigned_32;
   begin
      if Is_Void_Tree (T) then
         return False;
      end if;
      K := Tree_Key (T);
      if Length (Ctx.Gen_Inst_Tag) > 0
        and then Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Inst_Tagged_Key (K, To_String (Ctx.Gen_Inst_Tag)))
      then
         return True;
      end if;
      return Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, K);
   end Has_Saved_Type_Range;

   procedure Eval_Static_Int_Ctx
     (Ctx          : Context;
      Node         : TREE;
      Val          : out Integer_64;
      Valid        : out Boolean;
      Depth        : Natural := 0;
      Ignore_Discs : Boolean := False)
   is
      SV  : TREE;
      Ovf : Boolean;
      K   : NODE_NAME;
   begin
      Val   := 0;
      Valid := False;
      if Is_Void_Tree (Node) or else Depth > 12 then
         return;
      end if;
      SV := Safe_SM_Value (Node);
      if Has_Static_Val (SV) and then KIND (SV) = DN_NUM_VAL then
         Eval_Int64_Checked (SV, Val, Ovf);
         Valid := not Ovf;
         return;
      end if;
      K := KIND (Node);
      if K = DN_PARENTHESIZED then
         Eval_Static_Int_Ctx (Ctx, D (AS_EXP, Node), Val, Valid, Depth + 1, Ignore_Discs);
         return;
      elsif K = DN_USED_OBJECT_ID or else K = DN_USED_NAME_ID then
         declare
            Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Node)));
            DK  : Unsigned_32;
         begin
            if Is_Void_Tree (Def) then
               return;
            end if;
            if Ignore_Discs and then KIND (Def) = DN_DISCRIMINANT_ID then
               return;
            end if;
            DK := Tree_Key (Def);
            if Var_Maps.Contains (Ctx.Vars, DK) then
               declare
                  VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, DK);
               begin
                  if VI.Kind = VK_Const_Int then
                     Val   := VI.Const_I64;
                     Valid := True;
                     return;
                  end if;
               end;
            end if;
            if KIND (Def) = DN_CONSTANT_ID
              and then not DB (SM_RENAMES_OBJ, Def)
              and then Is_Void_Tree (D (SM_ADDRESS, Def))
              and then not Is_Void_Tree (D (SM_INIT_EXP, Def))
            then
               declare
                  IV  : Integer_64;
                  IOk : Boolean;
                  OT  : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                  OSt : Boolean;
                  OLo, OHi : Integer_64;
               begin
                  Eval_Static_Int_Ctx (Ctx, D (SM_INIT_EXP, Def), IV, IOk, Depth + 1, Ignore_Discs);
                  if IOk and then not Is_Void_Tree (OT)
                    and then (KIND (OT) = DN_INTEGER or else KIND (OT) = DN_ENUMERATION)
                  then
                     Get_Discrete_Bounds (OT, OSt, OLo, OHi);
                     if OSt and then IV >= OLo and then IV <= OHi then
                        Val   := IV;
                        Valid := True;
                     end if;
                  end if;
               end;
            end if;
         end;
         return;
      elsif K = DN_ATTRIBUTE then
         declare
            AD  : constant TREE := D (AS_USED_NAME_ID, Node);
            Pfx : constant TREE := D (AS_NAME, Node);
         begin
            if not Is_Void_Tree (AD) and then not Is_Void_Tree (Pfx)
              and then (Sym_Name (AD) = "FIRST" or else Sym_Name (AD) = "LAST")
            then
               declare
                  Def : constant TREE := Get_Name_Defn (Pfx);
               begin
                  if not Is_Void_Tree (Def) and then KIND (Def) in CLASS_TYPE_NAME then
                     declare
                        TS     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Def));
                        St     : Boolean;
                        Lo, Hi : Integer_64;
                     begin
                        if not Is_Void_Tree (TS) and then not Has_Saved_Type_Range (Ctx, TS) then
                           Get_Discrete_Bounds_Ctx (Ctx, TS, St, Lo, Hi, Ignore_Discs);
                           if St then
                              if Sym_Name (AD) = "FIRST" then
                                 Val := Lo;
                              else
                                 Val := Hi;
                              end if;
                              Valid := True;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
         return;
      elsif K = DN_FUNCTION_CALL then
         declare
            Des_N : TREE := D (AS_NAME, Node);
         begin
            while not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_SELECTED loop
               Des_N := D (AS_DESIGNATOR, Des_N);
            end loop;
            if not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_ATTRIBUTE
              and then not Is_Void_Tree (D (AS_USED_NAME_ID, Des_N))
              and then Sym_Name (D (AS_USED_NAME_ID, Des_N)) = "POS"
            then
               declare
                  NP_P : constant TREE := D (SM_NORMALIZED_PARAM_S, Node);
                  PL_P : SEQ_TYPE := MAKE;
                  A1_P : TREE := CONST_VOID;
               begin
                  if not Is_Void_Tree (NP_P) and then not IS_EMPTY (LIST (NP_P)) then
                     PL_P := LIST (NP_P);
                  elsif not Is_Void_Tree (D (AS_GENERAL_ASSOC_S, Node)) then
                     PL_P := LIST (D (AS_GENERAL_ASSOC_S, Node));
                  end if;
                  if not IS_EMPTY (PL_P) then
                     POP (PL_P, A1_P);
                     if KIND (A1_P) = DN_ASSOC or else KIND (A1_P) = DN_NAMED then
                        A1_P := D (AS_EXP, A1_P);
                     end if;
                     Eval_Static_Int_Ctx (Ctx, A1_P, Val, Valid, Depth + 1, Ignore_Discs);
                  end if;
               end;
               return;
            end if;
         end;
         declare
            FN_Def : constant TREE :=
              Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, Node))));
            ET     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Node));
         begin
            if Is_Void_Tree (FN_Def) or else KIND (FN_Def) /= DN_BLTN_OPERATOR_ID
              or else Is_Void_Tree (ET) or else not Is_Integer_Type (ET)
            then
               return;
            end if;
            declare
               Op_P   : constant Integer := DI (SM_OPERATOR, FN_Def);
               NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, Node);
               PL     : SEQ_TYPE;
               A1, A2 : TREE := CONST_VOID;
               V1, V2 : Integer_64 := 0;
               Ok1, Ok2 : Boolean := False;
               BT     : constant TREE := Subst_Base_Type (Ctx, ET);
               B_Bits : constant Natural := Scalar_Bits (BT);
               Res_V  : Integer_64 := 0;
               Res_Ok : Boolean := False;
               Safe_L : constant Integer_64 := 2_000_000_000;
            begin
               if not Is_Void_Tree (NP) and then not IS_EMPTY (LIST (NP)) then
                  PL := LIST (NP);
               else
                  PL := LIST (D (AS_GENERAL_ASSOC_S, Node));
               end if;
               if not IS_EMPTY (PL) then POP (PL, A1); end if;
               if not IS_EMPTY (PL) then POP (PL, A2); end if;
               if not Is_Void_Tree (A1) and then (KIND (A1) = DN_ASSOC or else KIND (A1) = DN_NAMED) then
                  A1 := D (AS_EXP, A1);
               end if;
               if not Is_Void_Tree (A2) and then (KIND (A2) = DN_ASSOC or else KIND (A2) = DN_NAMED) then
                  A2 := D (AS_EXP, A2);
               end if;
               if Op_P in 4 .. 6 then
                  Eval_Static_Int_Ctx (Ctx, A1, V1, Ok1, Depth + 1, Ignore_Discs);
                  if not Ok1 then return; end if;
                  if Op_P = 4 then
                     Res_V := V1; Res_Ok := True;
                  elsif Op_P = 5 and then V1 > Integer_64'First then
                     Res_V := -V1; Res_Ok := True;
                  elsif Op_P = 6 and then V1 > Integer_64'First then
                     Res_V := abs V1; Res_Ok := True;
                  end if;
               elsif Op_P in 13 .. 18 then
                  Eval_Static_Int_Ctx (Ctx, A1, V1, Ok1, Depth + 1, Ignore_Discs);
                  Eval_Static_Int_Ctx (Ctx, A2, V2, Ok2, Depth + 1, Ignore_Discs);
                  if not Ok1 or else not Ok2 then return; end if;
                  if Op_P = 13 then
                     if V1 >= -Safe_L and then V1 <= Safe_L and then V2 >= -Safe_L and then V2 <= Safe_L then
                        Res_V := V1 + V2; Res_Ok := True;
                     elsif B_Bits <= 32 and then V1 >= -2_147_483_648 and then V1 <= 2_147_483_647
                       and then V2 >= -2_147_483_648 and then V2 <= 2_147_483_647
                     then
                        Res_V := V1 + V2; Res_Ok := True;
                     end if;
                  elsif Op_P = 14 then
                     if V1 >= -Safe_L and then V1 <= Safe_L and then V2 >= -Safe_L and then V2 <= Safe_L then
                        Res_V := V1 - V2; Res_Ok := True;
                     elsif B_Bits <= 32 and then V1 >= -2_147_483_648 and then V1 <= 2_147_483_647
                       and then V2 >= -2_147_483_648 and then V2 <= 2_147_483_647
                     then
                        Res_V := V1 - V2; Res_Ok := True;
                     end if;
                  elsif Op_P = 15 then
                     if V1 >= -Safe_L and then V1 <= Safe_L and then V2 >= -Safe_L and then V2 <= Safe_L then
                        Res_V := V1 * V2; Res_Ok := True;
                     end if;
                  elsif Op_P = 16 then
                     if V2 /= 0 and then not (V1 = Integer_64'First and then V2 = -1) then
                        Res_V := V1 / V2; Res_Ok := True;
                     end if;
                  elsif Op_P = 17 then
                     if V2 /= 0 and then not (V1 = Integer_64'First and then V2 = -1) then
                        Res_V := V1 mod V2; Res_Ok := True;
                     end if;
                  elsif Op_P = 18 then
                     if V2 /= 0 and then not (V1 = Integer_64'First and then V2 = -1) then
                        Res_V := V1 rem V2; Res_Ok := True;
                     end if;
                  end if;
               end if;
               if Res_Ok then
                  if B_Bits <= 32 then
                     if Res_V >= -2_147_483_648 and then Res_V <= 2_147_483_647 then
                        Val   := Res_V;
                        Valid := True;
                     end if;
                  else
                     Val   := Res_V;
                     Valid := True;
                  end if;
               end if;
            end;
         end;
      end if;
   end Eval_Static_Int_Ctx;

   procedure Get_Discrete_Bounds_Ctx
     (Ctx          : Context;
      T            : TREE;
      Static       : out Boolean;
      First        : out Integer_64;
      Last         : out Integer_64;
      Ignore_Discs : Boolean := False)
   is
      R      : constant TREE := Subst_Resolve_Type (Ctx, T);
      St     : Boolean := False;
      Lo, Hi : Integer_64 := 0;
   begin
      Get_Discrete_Bounds (R, St, Lo, Hi);
      if not St and then not Is_Void_Tree (R)
        and then (KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION)
      then
         declare
            Rng : constant TREE := D (SM_RANGE, R);
         begin
            if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
               declare
                  Ok1, Ok2 : Boolean;
                  L_V, H_V : Integer_64;
               begin
                  Eval_Static_Int_Ctx (Ctx, D (AS_EXP1, Rng), L_V, Ok1, Ignore_Discs => Ignore_Discs);
                  if Ok1 then
                     Eval_Static_Int_Ctx (Ctx, D (AS_EXP2, Rng), H_V, Ok2, Ignore_Discs => Ignore_Discs);
                     if Ok2 then
                        St := True;
                        Lo := L_V;
                        Hi := H_V;
                     end if;
                  end if;
               end;
            end if;
         end;
      end if;
      Static := St;
      First  := Lo;
      Last   := Hi;
   end Get_Discrete_Bounds_Ctx;

   procedure Infer_Static_Int_Range
     (Ctx     : Context;
      E       : TREE;
      Has_Rng : out Boolean;
      Lo      : out Integer_64;
      Hi      : out Integer_64;
      Depth   : Natural := 0)
   is
      Safe_Add_Lim : constant Integer_64 := 1_000_000_000_000;
      Safe_Mul_Lim : constant Integer_64 := 2_000_000_000;
      SV           : Integer_64;
      SOk          : Boolean;
      K            : NODE_NAME;
   begin
      Has_Rng := False;
      Lo      := 0;
      Hi      := 0;
      if Is_Void_Tree (E) or else Depth > 6 then
         return;
      end if;
      Eval_Static_Int_Ctx (Ctx, E, SV, SOk);
      if SOk then
         Has_Rng := True;
         Lo      := SV;
         Hi      := SV;
         return;
      end if;
      K := KIND (E);
      if K = DN_PARENTHESIZED then
         Infer_Static_Int_Range (Ctx, D (AS_EXP, E), Has_Rng, Lo, Hi, Depth + 1);
         return;
      elsif K = DN_CONVERSION then
         declare
            ET      : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, E));
            Inner   : constant TREE := D (AS_EXP, E);
            Inner_T : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, Inner));
            St      : Boolean := False;
            SLo, SHi : Integer_64 := 0;
            Ok1     : Boolean := False;
            L1, H1  : Integer_64 := 0;
         begin
            if not Is_Void_Tree (ET)
              and then (KIND (ET) = DN_INTEGER or else KIND (ET) = DN_ENUMERATION)
              and then not Has_Saved_Type_Range (Ctx, ET)
            then
               Get_Discrete_Bounds_Ctx (Ctx, ET, St, SLo, SHi);
               if not Is_Void_Tree (Inner_T)
                 and then (KIND (Inner_T) = DN_INTEGER or else KIND (Inner_T) = DN_ENUMERATION
                           or else KIND (Inner_T) = DN_UNIVERSAL_INTEGER
                           or else KIND (Inner_T) = DN_ANY_INTEGER)
               then
                  Infer_Static_Int_Range (Ctx, Inner, Ok1, L1, H1, Depth + 1);
               end if;
               if St and then SLo <= SHi and then Ctx.Enable_Checks then
                  if Ok1 then
                     declare
                        RLo : constant Integer_64 := Max_I64 (L1, SLo);
                        RHi : constant Integer_64 := Min_I64 (H1, SHi);
                     begin
                        if RLo <= RHi then
                           Has_Rng := True;
                           Lo      := RLo;
                           Hi      := RHi;
                           return;
                        end if;
                     end;
                  end if;
                  Has_Rng := True;
                  Lo      := SLo;
                  Hi      := SHi;
               elsif Ok1 then
                  Has_Rng := True;
                  Lo      := L1;
                  Hi      := H1;
               end if;
            end if;
         end;
         return;
      elsif K = DN_USED_OBJECT_ID then
         declare
            Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, E)));
            DK  : Unsigned_32;
         begin
            if Is_Void_Tree (Def) then
               return;
            end if;
            DK := Tree_Key (Def);
            if Var_Maps.Contains (Ctx.Vars, DK) then
               declare
                  IVar : constant Var_Info := Var_Maps.Element (Ctx.Vars, DK);
               begin
                  if IVar.Has_Static_Rng then
                     Has_Rng := True;
                     Lo      := IVar.Rng_Lo;
                     Hi      := IVar.Rng_Hi;
                     return;
                  end if;
               end;
            end if;
            if (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID
                or else KIND (Def) = DN_IN_ID or else KIND (Def) = DN_IN_OUT_ID)
              and then not ((KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID)
                            and then (DB (SM_RENAMES_OBJ, Def) or else not Is_Void_Tree (D (SM_ADDRESS, Def))))
            then
               declare
                  OT     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
                  St     : Boolean;
                  SLo, SHi : Integer_64;
               begin
                  if not Is_Void_Tree (OT)
                    and then (KIND (OT) = DN_INTEGER or else KIND (OT) = DN_ENUMERATION)
                    and then not Has_Saved_Type_Range (Ctx, OT)
                  then
                     Get_Discrete_Bounds_Ctx (Ctx, OT, St, SLo, SHi);
                     if St and then SLo <= SHi then
                        Has_Rng := True;
                        Lo      := SLo;
                        Hi      := SHi;
                     end if;
                  end if;
               end;
            end if;
         end;
         return;
      elsif K = DN_INDEXED or else K = DN_SELECTED then
         declare
            ET     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, E));
            St     : Boolean;
            SLo, SHi : Integer_64;
         begin
            if K = DN_SELECTED then
               declare
                  Des : constant TREE := D (AS_DESIGNATOR, E);
                  Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
               begin
                  if not Is_Void_Tree (Def)
                    and then (KIND (Def) = DN_VARIABLE_ID or else KIND (Def) = DN_CONSTANT_ID)
                    and then (DB (SM_RENAMES_OBJ, Def) or else not Is_Void_Tree (D (SM_ADDRESS, Def)))
                  then
                     return;
                  end if;
               end;
            end if;
            if not Is_Void_Tree (ET)
              and then (KIND (ET) = DN_INTEGER or else KIND (ET) = DN_ENUMERATION)
              and then not Has_Saved_Type_Range (Ctx, ET)
            then
               Get_Discrete_Bounds_Ctx (Ctx, ET, St, SLo, SHi);
               if St and then SLo <= SHi then
                  Has_Rng := True;
                  Lo      := SLo;
                  Hi      := SHi;
               end if;
            end if;
         end;
         return;
      elsif K = DN_FUNCTION_CALL then
         declare
            Des_N : TREE := D (AS_NAME, E);
         begin
            while not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_SELECTED loop
               Des_N := D (AS_DESIGNATOR, Des_N);
            end loop;
            if not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_ATTRIBUTE
              and then Sym_Name (D (AS_USED_NAME_ID, Des_N)) = "POS"
            then
               declare
                  NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, E);
                  PL     : SEQ_TYPE := MAKE;
                  A1     : TREE := CONST_VOID;
                  Ok1    : Boolean := False;
                  L1, H1 : Integer_64 := 0;
               begin
                  if not Is_Void_Tree (NP) and then not IS_EMPTY (LIST (NP)) then
                     PL := LIST (NP);
                  elsif not Is_Void_Tree (D (AS_GENERAL_ASSOC_S, E)) then
                     PL := LIST (D (AS_GENERAL_ASSOC_S, E));
                  end if;
                  if not IS_EMPTY (PL) then
                     POP (PL, A1);
                     if not Is_Void_Tree (A1) and then (KIND (A1) = DN_ASSOC or else KIND (A1) = DN_NAMED) then
                        A1 := D (AS_EXP, A1);
                     end if;
                     Infer_Static_Int_Range (Ctx, A1, Ok1, L1, H1, Depth + 1);
                     if Ok1 then
                        Has_Rng := True;
                        Lo      := L1;
                        Hi      := H1;
                        return;
                     end if;
                  end if;
                  -- Fall back to base discrete bounds of T in T'Pos(X)
                  declare
                     Pfx      : TREE := D (AS_NAME, Des_N);
                     Pfx_T    : TREE := CONST_VOID;
                     BT       : TREE;
                     St       : Boolean;
                     SLo, SHi : Integer_64;
                  begin
                     if not Is_Void_Tree (Pfx) and then KIND (Pfx) = DN_ATTRIBUTE
                       and then Sym_Name (D (AS_USED_NAME_ID, Pfx)) = "BASE"
                     then
                        Pfx := D (AS_NAME, Pfx);
                     end if;
                     if not Is_Void_Tree (Pfx) then
                        declare
                           Df : constant TREE := Get_Name_Defn (Pfx);
                        begin
                           if not Is_Void_Tree (Df) and then KIND (Df) in CLASS_TYPE_NAME then
                              Pfx_T := Subst_Tree (Ctx, D (SM_TYPE_SPEC, Df));
                           end if;
                        end;
                     end if;
                     BT := Subst_Base_Type (Ctx, Pfx_T);
                     if not Is_Void_Tree (BT)
                       and then (KIND (BT) = DN_ENUMERATION or else KIND (BT) = DN_INTEGER)
                       and then not Has_Saved_Type_Range (Ctx, BT)
                     then
                        Get_Discrete_Bounds_Ctx (Ctx, BT, St, SLo, SHi);
                        if St and then SLo <= SHi then
                           Has_Rng := True;
                           Lo      := SLo;
                           Hi      := SHi;
                        end if;
                     end if;
                  end;
                  return;
               end;
            end if;
         end;
         if not Ctx.Enable_Checks then
            return;
         end if;
         declare
            FN_Def : constant TREE :=
              Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, E))));
            ET     : constant TREE := Subst_Resolve_Type (Ctx, D (SM_EXP_TYPE, E));
         begin
            if not Is_Void_Tree (FN_Def)
              and then KIND (FN_Def) = DN_BLTN_OPERATOR_ID
              and then not Is_Void_Tree (ET)
              and then Is_Integer_Type (ET)
            then
               declare
                  Op_P   : constant Integer := DI (SM_OPERATOR, FN_Def);
                  NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, E);
                  PL     : SEQ_TYPE;
                  A1, A2 : TREE := CONST_VOID;
               begin
                  if Op_P in 4 .. 6 or else Op_P in 13 .. 18 or else Op_P = 20 then
                     if not Is_Void_Tree (NP) and then not IS_EMPTY (LIST (NP)) then
                        PL := LIST (NP);
                     else
                        PL := LIST (D (AS_GENERAL_ASSOC_S, E));
                     end if;
                     if not IS_EMPTY (PL) then POP (PL, A1); end if;
                     if not IS_EMPTY (PL) then POP (PL, A2); end if;
                     if not Is_Void_Tree (A1) and then (KIND (A1) = DN_ASSOC or else KIND (A1) = DN_NAMED) then
                        A1 := D (AS_EXP, A1);
                     end if;
                     if not Is_Void_Tree (A2) and then (KIND (A2) = DN_ASSOC or else KIND (A2) = DN_NAMED) then
                        A2 := D (AS_EXP, A2);
                     end if;
                     if Op_P = 17 then
                        declare
                           MV  : Integer_64;
                           MOk : Boolean;
                        begin
                           Eval_Static_Int_Ctx (Ctx, A2, MV, MOk);
                           if MOk and then MV > 0 then
                              Has_Rng := True;
                              Lo      := 0;
                              Hi      := MV - 1;
                           end if;
                        end;
                     elsif Op_P = 18 then
                        declare
                           MV  : Integer_64;
                           MOk : Boolean;
                           Ok1 : Boolean;
                           L1, H1 : Integer_64;
                        begin
                           Eval_Static_Int_Ctx (Ctx, A2, MV, MOk);
                           if MOk and then MV > 0 then
                              Infer_Static_Int_Range (Ctx, A1, Ok1, L1, H1, Depth + 1);
                              Has_Rng := True;
                              if Ok1 and then L1 >= 0 then
                                 Lo := 0;
                              else
                                 Lo := -(MV - 1);
                              end if;
                              Hi := MV - 1;
                           end if;
                        end;
                     elsif Op_P = 16 then
                        declare
                           DV  : Integer_64;
                           DOk : Boolean;
                           Ok1 : Boolean;
                           L1, H1 : Integer_64;
                        begin
                           Eval_Static_Int_Ctx (Ctx, A2, DV, DOk);
                           if DOk and then DV > 0 then
                              Infer_Static_Int_Range (Ctx, A1, Ok1, L1, H1, Depth + 1);
                              if Ok1 then
                                 Has_Rng := True;
                                 Lo      := L1 / DV;
                                 Hi      := H1 / DV;
                              end if;
                           end if;
                        end;
                     elsif Op_P in 4 .. 6 then
                        declare
                           Ok1    : Boolean;
                           L1, H1 : Integer_64;
                        begin
                           Infer_Static_Int_Range (Ctx, A1, Ok1, L1, H1, Depth + 1);
                           if Ok1 then
                              if Op_P = 4 then
                                 Has_Rng := True; Lo := L1; Hi := H1;
                              elsif Op_P = 5 and then L1 > Integer_64'First then
                                 Has_Rng := True; Lo := -H1; Hi := -L1;
                              elsif Op_P = 6 and then L1 > Integer_64'First then
                                 Has_Rng := True;
                                 if L1 >= 0 then
                                    Lo := L1; Hi := H1;
                                 elsif H1 <= 0 then
                                    Lo := -H1; Hi := -L1;
                                 else
                                    Lo := 0; Hi := Max_I64 (-L1, H1);
                                 end if;
                              end if;
                           end if;
                        end;
                     elsif Op_P in 13 .. 15 and then not Is_Void_Tree (A1) and then not Is_Void_Tree (A2) then
                        declare
                           Ok1, Ok2 : Boolean;
                           L1, H1   : Integer_64;
                           L2, H2   : Integer_64;
                        begin
                           Infer_Static_Int_Range (Ctx, A1, Ok1, L1, H1, Depth + 1);
                           Infer_Static_Int_Range (Ctx, A2, Ok2, L2, H2, Depth + 1);
                           if Ok1 and then Ok2 then
                              if Op_P = 13
                                and then L1 >= -Safe_Add_Lim and then H1 <= Safe_Add_Lim
                                and then L2 >= -Safe_Add_Lim and then H2 <= Safe_Add_Lim
                              then
                                 Has_Rng := True;
                                 Lo      := L1 + L2;
                                 Hi      := H1 + H2;
                              elsif Op_P = 14
                                and then L1 >= -Safe_Add_Lim and then H1 <= Safe_Add_Lim
                                and then L2 >= -Safe_Add_Lim and then H2 <= Safe_Add_Lim
                              then
                                 Has_Rng := True;
                                 Lo      := L1 - H2;
                                 Hi      := H1 - L2;
                              elsif Op_P = 15
                                and then L1 >= -Safe_Mul_Lim and then H1 <= Safe_Mul_Lim
                                and then L2 >= -Safe_Mul_Lim and then H2 <= Safe_Mul_Lim
                              then
                                 declare
                                    P1 : constant Integer_64 := L1 * L2;
                                    P2 : constant Integer_64 := L1 * H2;
                                    P3 : constant Integer_64 := H1 * L2;
                                    P4 : constant Integer_64 := H1 * H2;
                                 begin
                                    Has_Rng := True;
                                    Lo      := Min_I64 (Min_I64 (P1, P2), Min_I64 (P3, P4));
                                    Hi      := Max_I64 (Max_I64 (P1, P2), Max_I64 (P3, P4));
                                 end;
                              end if;
                           end if;
                        end;
                     elsif Op_P = 20 and then not Is_Void_Tree (A1) and then not Is_Void_Tree (A2) then
                        declare
                           BV     : Integer_64;
                           BOk    : Boolean;
                           Ok2    : Boolean;
                           L2, H2 : Integer_64;
                        begin
                           Eval_Static_Int_Ctx (Ctx, A1, BV, BOk);
                           if BOk and then BV = 2 then
                              Infer_Static_Int_Range (Ctx, A2, Ok2, L2, H2, Depth + 1);
                              if Ok2 and then L2 >= 0 and then H2 <= 30 then
                                 declare
                                    PLo : Integer_64 := 1;
                                    PHi : Integer_64 := 1;
                                 begin
                                    for Sh in 1 .. Natural (L2) loop
                                       PLo := PLo * 2;
                                    end loop;
                                    for Sh in 1 .. Natural (H2) loop
                                       PHi := PHi * 2;
                                    end loop;
                                    Has_Rng := True;
                                    Lo      := PLo;
                                    Hi      := PHi;
                                 end;
                              end if;
                           end if;
                        end;
                     end if;
                  end if;
               end;
            end if;
         end;
      end if;
   end Infer_Static_Int_Range;

   function Tree_Can_Exec_User_Code (Ctx : Context; Node : TREE) return Boolean is
      K : NODE_NAME;
   begin
      if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = 0 then
         return False;
      end if;
      K := KIND (Node);
      if K not in CLASS_ALL_SOURCE
        or else K = DN_SUBPROGRAM_BODY
        or else K = DN_TASK_BODY
        or else K = DN_GENERIC_DECL
      then
         return False;
      end if;
      if K = DN_INSTANTIATION then
         declare
            GID : constant TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, Node))));
         begin
            if not Is_Void_Tree (GID) and then Is_Predefined_Top_Decl (GID)
              and then (Sym_Name (GID) = "UNCHECKED_DEALLOCATION"
                        or else Sym_Name (GID) = "UNCHECKED_CONVERSION")
            then
               return False;
            end if;
         end;
         return True;
      end if;
      if K = DN_NULLARY_CALL
        or else K = DN_PROCEDURE_CALL
        or else K = DN_ENTRY_CALL
        or else K = DN_QUALIFIED_ALLOCATOR
        or else K = DN_SUBTYPE_ALLOCATOR
        or else K = DN_PACKAGE_BODY
        or else K = DN_TASK_DECL
        or else K = DN_TASK_SPEC
        or else K = DN_STUB
      then
         return True;
      end if;
      if K = DN_FUNCTION_CALL then
         declare
            Des_N  : TREE := D (AS_NAME, Node);
            FN_Def : TREE;
            NP     : constant TREE := D (SM_NORMALIZED_PARAM_S, Node);
         begin
            while not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_SELECTED loop
               Des_N := D (AS_DESIGNATOR, Des_N);
            end loop;
            if not Is_Void_Tree (Des_N) and then KIND (Des_N) = DN_ATTRIBUTE then
               if not Is_Void_Tree (NP) then
                  return Tree_Can_Exec_User_Code (Ctx, NP);
               end if;
               return Tree_Can_Exec_User_Code (Ctx, D (AS_GENERAL_ASSOC_S, Node));
            end if;
            FN_Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (D (AS_NAME, Node))));
            if Is_Void_Tree (FN_Def) or else KIND (FN_Def) /= DN_BLTN_OPERATOR_ID then
               return True;
            end if;
            if not Is_Void_Tree (NP) then
               return Tree_Can_Exec_User_Code (Ctx, NP);
            end if;
            return Tree_Can_Exec_User_Code (Ctx, D (AS_GENERAL_ASSOC_S, Node));
         end;
      end if;
      if ARITY (Node) = ARBITRARY then
         declare
            L    : SEQ_TYPE := LIST (Node);
            Item : TREE;
         begin
            while not IS_EMPTY (L) loop
               POP (L, Item);
               if Tree_Can_Exec_User_Code (Ctx, Item) then
                  return True;
               end if;
            end loop;
         end;
      else
         for I in 1 .. ARITIES'Pos (ARITY (Node)) loop
            if Tree_Can_Exec_User_Code (Ctx, DABS (I, Node)) then
               return True;
            end if;
         end loop;
      end if;
      return False;
   end Tree_Can_Exec_User_Code;

   procedure Mark_Spec_Subps_No_Elab_Check (Ctx : Context; Spec_Node : TREE) is
      procedure Mark_List (DS : TREE) is
         L    : SEQ_TYPE;
         Item : TREE;
      begin
         if Is_Void_Tree (DS) then
            return;
         end if;
         L := LIST (DS);
         while not IS_EMPTY (L) loop
            POP (L, Item);
            if KIND (Item) = DN_SUBPROG_ENTRY_DECL and then Is_Void_Tree (D (AS_UNIT_KIND, Item)) then
               declare
                  SID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, Item));
               begin
                  if not Is_Void_Tree (SID) and then KIND (SID) /= DN_GENERIC_ID then
                     U32_Sets.Include (Ctx.No_Elab_Check_Subps, Tree_Key (SID));
                  end if;
               end;
            end if;
         end loop;
      end Mark_List;
   begin
      if not Is_Void_Tree (Spec_Node) and then KIND (Spec_Node) = DN_PACKAGE_SPEC then
         Mark_List (D (AS_DECL_S1, Spec_Node));
         Mark_List (D (AS_DECL_S2, Spec_Node));
      end if;
   end Mark_Spec_Subps_No_Elab_Check;

   procedure Bind_Temp_Var
     (Ctx   : Context;
      Scope : in out Temp_Var_Scope;
      Key   : Unsigned_32;
      Val   : Var_Info)
   is
      Entry_S : Saved_Var_Entry;
   begin
      Entry_S.Key := Key;
      if Var_Maps.Contains (Ctx.Vars, Key) then
         Entry_S.Had_Prev := True;
         Entry_S.Prev_Var := Var_Maps.Element (Ctx.Vars, Key);
      end if;
      Var_Maps.Include (Ctx.Vars, Key, Val);
      Temp_Var_Vecs.Append (Scope, Entry_S);
   end Bind_Temp_Var;

   procedure Restore_Temp_Vars
     (Ctx   : Context;
      Scope : in out Temp_Var_Scope)
   is
   begin
      for I in reverse 0 .. Integer (Temp_Var_Vecs.Length (Scope)) - 1 loop
         declare
            SB : constant Saved_Var_Entry := Temp_Var_Vecs.Element (Scope, I);
         begin
            if SB.Had_Prev then
               Var_Maps.Include (Ctx.Vars, SB.Key, SB.Prev_Var);
            elsif Var_Maps.Contains (Ctx.Vars, SB.Key) then
               Var_Maps.Delete (Ctx.Vars, SB.Key);
            end if;
         end;
      end loop;
      Temp_Var_Vecs.Clear (Scope);
   end Restore_Temp_Vars;

   function Save_Subp_State (Ctx : Context) return Subp_State_Snapshot is
      Snap : Subp_State_Snapshot;
   begin
      Snap.Cur_Subp_Key                := Ctx.Cur_Subp_Key;
      Snap.Cur_Subp_Node               := Ctx.Cur_Subp_Node;
      Snap.Cur_Dbg_Scope               := Ctx.Cur_Dbg_Scope;
      Snap.Cur_Ret_Type                := Ctx.Cur_Ret_Type;
      Snap.Cur_Ret_Comp                := Ctx.Cur_Ret_Comp;
      Snap.Cur_Ret_Uncon               := Ctx.Cur_Ret_Uncon;
      Snap.Cur_Ret_Ptr                 := Ctx.Cur_Ret_Ptr;
      Snap.Cur_NRVO_Var_Key            := Ctx.Cur_NRVO_Var_Key;
      Snap.Cur_Frame_Reg               := Ctx.Cur_Frame_Reg;
      Snap.Cur_SL_Reg                  := Ctx.Cur_SL_Reg;
      Snap.Cur_Master_Reg              := Ctx.Cur_Master_Reg;
      Snap.Cur_Task_Reg                := Ctx.Cur_Task_Reg;
      Snap.Cur_Task_Exit_Lbl           := Ctx.Cur_Task_Exit_Lbl;
      Snap.Cur_Task_Base_Cleanup_Depth := Ctx.Cur_Task_Base_Cleanup_Depth;
      Snap.Cur_Is_Func                 := Ctx.Cur_Is_Func;
      Snap.Has_Stubs                   := Ctx.Has_Stubs;
      Snap.In_Lib_Pkg_Body             := Ctx.In_Lib_Pkg_Body;
      Snap.In_Local_Subu_Pkg           := Ctx.In_Local_Subu_Pkg;
      Snap.Cur_Task_Group_Id           := Ctx.Cur_Task_Group_Id;
      Loop_Vecs.Copy_Vector (Snap.Loops, Ctx.Loops);
      Handler_Vecs.Copy_Vector (Snap.Handlers, Ctx.Handlers);
      Copy_Out_Vecs.Copy_Vector (Snap.Copy_Outs, Ctx.Copy_Outs);
      Snap.Saved_Display_Reg           := Ctx.Saved_Display_Reg;
      Cleanup_Vecs.Copy_Vector (Snap.Cleanups, Ctx.Cleanups);
      Accept_Vecs.Copy_Vector (Snap.Accept_Frames, Ctx.Accept_Frames);
      I64_Maps.Copy_Map (Snap.Label_Cleanup_Depths, Ctx.Label_Cleanup_Depths);
      U64_Str_Maps.Copy_Map (Snap.Uplevel_Cache, Ctx.Uplevel_Cache);
      return Snap;
   end Save_Subp_State;

   procedure Reset_Subp_State (Ctx : Context) is
   begin
      Ctx.Cur_NRVO_Var_Key            := 0;
      Ctx.Cur_Frame_Reg               := Null_Unbounded_String;
      Ctx.Cur_Master_Reg              := Null_Unbounded_String;
      Ctx.Cur_Task_Reg                := Null_Unbounded_String;
      Ctx.Cur_Task_Exit_Lbl           := Null_Unbounded_String;
      Ctx.Cur_Task_Base_Cleanup_Depth := 0;
      Ctx.Has_Stubs                   := False;
      Ctx.In_Lib_Pkg_Body             := False;
      Ctx.In_Local_Subu_Pkg           := False;
      Ctx.Cur_Task_Group_Id           := 0;
      Loop_Vecs.Clear (Ctx.Loops);
      Handler_Vecs.Clear (Ctx.Handlers);
      Copy_Out_Vecs.Clear (Ctx.Copy_Outs);
      Ctx.Saved_Display_Reg           := Null_Unbounded_String;
      Cleanup_Vecs.Clear (Ctx.Cleanups);
      Accept_Vecs.Clear (Ctx.Accept_Frames);
      I64_Maps.Clear (Ctx.Label_Cleanup_Depths);
      U64_Str_Maps.Clear (Ctx.Uplevel_Cache);
   end Reset_Subp_State;

   procedure Restore_Subp_State (Ctx : Context; Snap : Subp_State_Snapshot) is
   begin
      Ctx.Cur_Subp_Key                := Snap.Cur_Subp_Key;
      Ctx.Cur_Subp_Node               := Snap.Cur_Subp_Node;
      Ctx.Cur_Dbg_Scope               := Snap.Cur_Dbg_Scope;
      Ctx.Cur_Ret_Type                := Snap.Cur_Ret_Type;
      Ctx.Cur_Ret_Comp                := Snap.Cur_Ret_Comp;
      Ctx.Cur_Ret_Uncon               := Snap.Cur_Ret_Uncon;
      Ctx.Cur_Ret_Ptr                 := Snap.Cur_Ret_Ptr;
      Ctx.Cur_NRVO_Var_Key            := Snap.Cur_NRVO_Var_Key;
      Ctx.Cur_Frame_Reg               := Snap.Cur_Frame_Reg;
      Ctx.Cur_SL_Reg                  := Snap.Cur_SL_Reg;
      Ctx.Cur_Master_Reg              := Snap.Cur_Master_Reg;
      Ctx.Cur_Task_Reg                := Snap.Cur_Task_Reg;
      Ctx.Cur_Task_Exit_Lbl           := Snap.Cur_Task_Exit_Lbl;
      Ctx.Cur_Task_Base_Cleanup_Depth := Snap.Cur_Task_Base_Cleanup_Depth;
      Ctx.Cur_Is_Func                 := Snap.Cur_Is_Func;
      Ctx.Has_Stubs                   := Snap.Has_Stubs;
      Ctx.In_Lib_Pkg_Body             := Snap.In_Lib_Pkg_Body;
      Ctx.In_Local_Subu_Pkg           := Snap.In_Local_Subu_Pkg;
      Ctx.Cur_Task_Group_Id           := Snap.Cur_Task_Group_Id;
      Ctx.Loops                       := Snap.Loops;
      Ctx.Handlers                    := Snap.Handlers;
      Ctx.Copy_Outs                   := Snap.Copy_Outs;
      Ctx.Saved_Display_Reg           := Snap.Saved_Display_Reg;
      Ctx.Cleanups                    := Snap.Cleanups;
      Ctx.Accept_Frames               := Snap.Accept_Frames;
      Ctx.Label_Cleanup_Depths        := Snap.Label_Cleanup_Depths;
      Ctx.Uplevel_Cache               := Snap.Uplevel_Cache;
   end Restore_Subp_State;

   function Save_Eval_State (Ctx : Context) return Saved_Eval_Snapshot is
      Snap : Saved_Eval_Snapshot;
   begin
      Saved_Range_Maps.Copy_Map (Snap.Type_Ranges, Ctx.Saved_Type_Ranges);
      Saved_Range_Maps.Copy_Map (Snap.Var_Ranges, Ctx.Saved_Var_Ranges);
      Saved_Range_Maps.Copy_Map (Snap.Var_Acc_Ranges, Ctx.Saved_Var_Acc_Ranges);
      Saved_Disc_Maps.Copy_Map (Snap.Type_Discs, Ctx.Saved_Type_Discs);
      Saved_Disc_Maps.Copy_Map (Snap.Var_Discs, Ctx.Saved_Var_Discs);
      Saved_Expr_Maps.Copy_Map (Snap.Expr_Vals, Ctx.Saved_Expr_Vals);
      return Snap;
   end Save_Eval_State;

   procedure Restore_Eval_State (Ctx : Context; Snap : Saved_Eval_Snapshot) is
   begin
      Ctx.Saved_Type_Ranges    := Snap.Type_Ranges;
      Ctx.Saved_Var_Ranges     := Snap.Var_Ranges;
      Ctx.Saved_Var_Acc_Ranges := Snap.Var_Acc_Ranges;
      Ctx.Saved_Type_Discs     := Snap.Type_Discs;
      Ctx.Saved_Var_Discs      := Snap.Var_Discs;
      Ctx.Saved_Expr_Vals      := Snap.Expr_Vals;
   end Restore_Eval_State;

   procedure Emit_Stub_Restores (Ctx : Context) is
   begin
      if Length (Ctx.Saved_Display_Reg) > 0 then
         Emit_Inst (Ctx.E, "call @__ada_display_pop_to(" & To_String (Ctx.Saved_Display_Reg) & ")");
      end if;
   end Emit_Stub_Restores;

   function Emit_Sym_Addr
     (Ctx        : Context;
      Sym        : String;
      Is_Display : Boolean;
      Pfx        : String := "ga") return String
   is
      R : constant String := Next_Reg (Ctx.E, Pfx);
   begin
      if Is_Display then
         declare
            K : constant String := Next_Reg (Ctx.E, Pfx & "k");
         begin
            Emit_Inst (Ctx.E, K & " = addr " & Sym);
            Emit_Inst (Ctx.E, R & " = call @__ada_display_lookup(" & K & ")");
            return R;
         end;
      else
         Emit_Inst (Ctx.E, R & " = addr " & Sym);
         return R;
      end if;
   end Emit_Sym_Addr;

   procedure Emit_Display_Push_Slot
     (Ctx     : Context;
      Sym     : String;
      Val_Ptr : String;
      Pfx     : String := "dp")
   is
      Nd : constant String := Next_Reg (Ctx.E, Pfx & "n");
      K  : constant String := Next_Reg (Ctx.E, Pfx & "k");
   begin
      Add_Global_Decl (Ctx.E, Sym, Format_Data_Item ("export", Sym, "i8", ".i8 0", 1));
      Emit_Entry_Alloca (Ctx.E, Nd & " = alloca array(4, ptr), align " & Al_Ptr (Ctx));
      Emit_Inst (Ctx.E, K & " = addr " & Sym);
      Emit_Inst (Ctx.E, "call @__ada_display_push(" & Nd & ", " & K & ", " & Val_Ptr & ")");
   end Emit_Display_Push_Slot;

   function Emit_Display_Alloc_Push
     (Ctx       : Context;
      Sym       : String;
      Byte_Size : Natural;
      Pfx       : String := "da") return String
   is
      K   : constant String := Next_Reg (Ctx.E, Pfx & "k");
      R   : constant String := Next_Reg (Ctx.E, Pfx & "p");
      Eff : constant Natural := Max_Nat (8, Byte_Size);
   begin
      Add_Global_Decl (Ctx.E, Sym, Format_Data_Item ("export", Sym, "i8", ".i8 0", 1));
      Emit_Inst (Ctx.E, K & " = addr " & Sym);
      Emit_Inst (Ctx.E, R & " = call @__ada_display_alloc_push(" & K & ", " & Img (Eff) & ")");
      return R;
   end Emit_Display_Alloc_Push;

   function Is_Static_Nonneg_I32 (S : String) return Boolean is
      V : Integer_64 := 0;
   begin
      if S'Length = 0 or else S'Length > 10 then
         return False;
      end if;
      for I in S'Range loop
         if S (I) < '0' or else S (I) > '9' then
            return False;
         end if;
         V := V * 10 + Integer_64 (Character'Pos (S (I)) - Character'Pos ('0'));
      end loop;
      return V <= 2_147_483_647;
   end Is_Static_Nonneg_I32;

   function Emit_Elem_Ptr
     (Ctx      : Context;
      ETI      : Type_Info;
      Base_Ptr : String;
      Idx_64   : String;
      Idx_Ty   : String := "i64") return String
   is
      EP : constant String := Next_Reg (Ctx.E, "ep");
   begin
      if ETI.Kind = TK_Constrained_Array and then not ETI.Is_Dynamic then
         declare
            Stride : constant Natural := Elem_Storage_Size (Ctx, ETI);
            BOff   : constant String := Next_Reg (Ctx.E, "ebo");
         begin
            Emit_Inst (Ctx.E, BOff & " = mul." & Idx_Ty & " " & Idx_64 & ", " & Img (Stride));
            Emit_Inst (Ctx.E, EP & " = ptr_add." & Idx_Ty & " " & Base_Ptr & ", " & BOff);
         end;
      else
         Emit_Inst (Ctx.E, EP & " = elem_ptr " & Elem_Storage_Pir_Type (Ctx, ETI) & ", " & Base_Ptr & ", " & Idx_64);
      end if;
      return EP;
   end Emit_Elem_Ptr;

   procedure Ensure_Runtime_Externs (Ctx : Context) is
      Arr_Desc_Fields : Unbounded_String := To_Unbounded_String ("ptr");

      procedure Ext_C
        (Name   : String;
         Params : String := "";
         Ret    : String := "void";
         Attrs  : String := "")
      is
         Tail : constant String := A83_Strings.Sel_Str (Attrs'Length > 0, ", " & Attrs, "");
      begin
         Add_Extern_Func (Ctx.E, Name,
           ".proc extern " & Name & " (" & Params & ") : " & Ret & ", cc ""c""" & Tail);
      end Ext_C;
   begin
      for D in 1 .. Max_Array_Dims loop
         Append (Arr_Desc_Fields, ", i64, i64");
      end loop;
      Append (Arr_Desc_Fields, ", i64");
      Add_Type_Decl (Ctx.E, Format_Agg_Type ("@__ada_arr_desc", "struct", To_String (Arr_Desc_Fields)));
      Add_Type_Decl (Ctx.E, Format_Agg_Type ("@__ada_bit_elem", "struct", "ptr, i64"));
      Ext_C ("@__ada_raise", "%tag: ptr", Attrs => "noreturn");
      Ext_C ("@__ada_unhandled_exception", "%tag: ptr", Attrs => "noreturn");
      Ext_C ("@__ada_clock_ns", Ret => "i64");
      Ext_C ("@__ada_cal_time_of", "%y: i32 signext, %m: i32 signext, %d: i32 signext, %s: i64", "i64");
      Ext_C ("@__ada_cal_split", "%t: i64, %y: ptr, %m: ptr, %d: ptr, %s: ptr");
      Ext_C ("@__ada_cal_year", "%t: i64", "i32", "signext");
      Ext_C ("@__ada_cal_month", "%t: i64", "i32", "signext");
      Ext_C ("@__ada_cal_day", "%t: i64", "i32", "signext");
      Ext_C ("@__ada_cal_seconds", "%t: i64", "i64");
      Ext_C ("@__ada_cstr_len", "%s: ptr", "i32", "nounwind, signext");
      Ext_C ("@__ada_img_i64", "%v: i64, %buf: ptr", "i32", "nounwind, signext");
      Ext_C ("@__ada_img_char", "%c: i8 zeroext, %buf: ptr", "i32", "nounwind, signext");
      Ext_C ("@__ada_val_i64", "%p: ptr, %n: i32 signext", "i64");
      Ext_C ("@__ada_val_char", "%p: ptr, %n: i32 signext", "i8", "zeroext");
      Ext_C ("@__ada_val_enum", "%p: ptr, %n: i32 signext, %tbl: ptr, %cnt: i32 signext", "i32", "signext");
      Ext_C ("@__ada_ipow_i32", "%b: i32 signext, %e: i32 signext, %chk: i32 signext", "i32", "signext");
      Ext_C ("@__ada_ipow_i64", "%b: i64, %e: i32 signext, %chk: i32 signext", "i64");
      Ext_C ("@__ada_fpow_f32", "%b: f32, %e: i32 signext", "f32");
      Ext_C ("@__ada_fpow_f64", "%b: f64, %e: i32 signext", "f64");
      Ext_C ("@__ada_f64_to_i64_round", "%x: f64, %lo: i64, %hi: i64, %chk: i32 signext", "i64");
      Ext_C ("@__ada_alloc", "%sz: i64", "ptr");
      Ext_C ("@__ada_alloc_aligned", "%sz: i64, %al: i64", "ptr");
      Ext_C ("@__ada_pool_alloc", "%up: ptr, %lim: i64, %sz: i64", "ptr");
      Ext_C ("@__ada_pool_alloc_aligned", "%up: ptr, %lim: i64, %sz: i64, %al: i64", "ptr");
      Ext_C ("@__ada_pool_free", "%up: ptr, %p: ptr");
      Ext_C ("@__ada_free", "%p: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_ss_mark", Ret => "i64", Attrs => "nounwind");
      Ext_C ("@__ada_ss_alloc", "%sz: i64, %al: i64", "ptr");
      Ext_C ("@__ada_ss_release", "%mark: i64", Attrs => "nounwind");
      Ext_C ("@__ada_int_width", "%lo: i64, %hi: i64", "i32", "nounwind, signext");
      Ext_C ("@__ada_enum_width", "%tbl: ptr, %cnt: i32 signext, %lo: i64, %hi: i64", "i32", "nounwind, signext");
      Ext_C ("@__ada_fixed_mantissa", "%lo: i64, %hi: i64, %bs: f64, %ss: f64", "i32", "nounwind, signext");
      Ext_C ("@__ada_fixed_large_ticks", "%lo: i64, %hi: i64, %bs: f64, %ss: f64", "i64", "nounwind");
      Ext_C ("@__ada_fixed_fore", "%lo: i64, %hi: i64, %bs: f64", "i32", "nounwind, signext");
      Ext_C ("@__ada_fixed_fore_rat", "%lo: i64, %hi: i64, %sn: i64, %sd: i64", "i32", "nounwind, signext");
      Ext_C ("@__ada_fixed_mul_i64", "%a: i64, %b: i64, %sn: i64, %sd: i64, %lo: i64, %hi: i64, %chk: i32 signext", "i64");
      Ext_C ("@__ada_fixed_div_i64", "%a: i64, %b: i64, %sn: i64, %sd: i64, %lo: i64, %hi: i64, %chk: i32 signext", "i64");
      Ext_C ("@__ada_fixed_mul_rat_i64", "%a: i64, %b: i64, %f1: i64, %f2: i64, %g1: i64, %g2: i64, %lo: i64, %hi: i64, %chk: i32 signext", "i64");
      Ext_C ("@__ada_fixed_div_rat_i64", "%a: i64, %b: i64, %f1: i64, %f2: i64, %g1: i64, %g2: i64, %lo: i64, %hi: i64, %chk: i32 signext", "i64");
      -- Chapter 14 I/O runtime (ada_rt_io.adb)
      Ext_C ("@__ada_tio_create", "%f: ptr, %m: i32 signext, %np: ptr, %nl: i32 signext, %fp: ptr, %fl: i32 signext");
      Ext_C ("@__ada_tio_open", "%f: ptr, %m: i32 signext, %np: ptr, %nl: i32 signext, %fp: ptr, %fl: i32 signext");
      Ext_C ("@__ada_tio_close", "%f: ptr");
      Ext_C ("@__ada_tio_delete", "%f: ptr");
      Ext_C ("@__ada_tio_reset", "%f: ptr");
      Ext_C ("@__ada_tio_reset_mode", "%f: ptr, %m: i32 signext");
      Ext_C ("@__ada_tio_is_open", "%f: ptr", "i8", "nounwind, zeroext");
      Ext_C ("@__ada_tio_mode", "%f: ptr", "i8", "zeroext");
      Ext_C ("@__ada_tio_name", "%f: ptr, %len: ptr", "ptr");
      Ext_C ("@__ada_tio_form", "%f: ptr, %len: ptr", "ptr");
      Ext_C ("@__ada_tio_standard_input", Ret => "i32", Attrs => "nounwind, signext");
      Ext_C ("@__ada_tio_standard_output", Ret => "i32", Attrs => "nounwind, signext");
      Ext_C ("@__ada_tio_current_input", Ret => "i32", Attrs => "nounwind, signext");
      Ext_C ("@__ada_tio_current_output", Ret => "i32", Attrs => "nounwind, signext");
      Ext_C ("@__ada_tio_set_input", "%f: ptr");
      Ext_C ("@__ada_tio_set_output", "%f: ptr");
      Ext_C ("@__ada_tio_set_line_length", "%f: ptr, %to: i32 signext");
      Ext_C ("@__ada_tio_set_page_length", "%f: ptr, %to: i32 signext");
      Ext_C ("@__ada_tio_line_length", "%f: ptr", "i32", "signext");
      Ext_C ("@__ada_tio_page_length", "%f: ptr", "i32", "signext");
      Ext_C ("@__ada_tio_col", "%f: ptr", "i32", "signext");
      Ext_C ("@__ada_tio_line", "%f: ptr", "i32", "signext");
      Ext_C ("@__ada_tio_page", "%f: ptr", "i32", "signext");
      Ext_C ("@__ada_tio_new_line", "%f: ptr, %sp: i32 signext");
      Ext_C ("@__ada_tio_new_page", "%f: ptr");
      Ext_C ("@__ada_tio_skip_line", "%f: ptr, %sp: i32 signext");
      Ext_C ("@__ada_tio_skip_page", "%f: ptr");
      Ext_C ("@__ada_tio_end_of_line", "%f: ptr", "i8", "zeroext");
      Ext_C ("@__ada_tio_end_of_page", "%f: ptr", "i8", "zeroext");
      Ext_C ("@__ada_tio_end_of_file", "%f: ptr", "i8", "zeroext");
      Ext_C ("@__ada_tio_set_col", "%f: ptr, %to: i32 signext");
      Ext_C ("@__ada_tio_set_line", "%f: ptr, %to: i32 signext");
      Ext_C ("@__ada_tio_put_char", "%f: ptr, %c: i8 zeroext");
      Ext_C ("@__ada_tio_put_str", "%f: ptr, %p: ptr, %n: i32 signext");
      Ext_C ("@__ada_tio_put_line", "%f: ptr, %p: ptr, %n: i32 signext");
      Ext_C ("@__ada_tio_get_char", "%f: ptr", "i8", "zeroext");
      Ext_C ("@__ada_tio_get_str", "%f: ptr, %p: ptr, %n: i32 signext");
      Ext_C ("@__ada_tio_get_line", "%f: ptr, %p: ptr, %fi: i32 signext, %n: i32 signext, %lo: ptr");
      Ext_C ("@__ada_tio_put_i64", "%f: ptr, %v: i64, %w: i32 signext, %b: i32 signext");
      Ext_C ("@__ada_tio_put_i64_str", "%d: ptr, %n: i32 signext, %v: i64, %b: i32 signext");
      Ext_C ("@__ada_tio_get_i64", "%f: ptr, %w: i32 signext", "i64");
      Ext_C ("@__ada_raise_data_error");
      Ext_C ("@__ada_tio_get_i64_str", "%s: ptr, %fi: i32 signext, %n: i32 signext, %lo: ptr", "i64");
      Ext_C ("@__ada_tio_put_f64", "%f: ptr, %v: f64, %fr: i32 signext, %af: i32 signext, %ex: i32 signext");
      Ext_C ("@__ada_tio_put_f64_str", "%d: ptr, %n: i32 signext, %v: f64, %af: i32 signext, %ex: i32 signext");
      Ext_C ("@__ada_tio_get_f64", "%f: ptr, %w: i32 signext", "f64");
      Ext_C ("@__ada_tio_get_f64_str", "%s: ptr, %fi: i32 signext, %n: i32 signext, %lo: ptr", "f64");
      Ext_C ("@__ada_tio_put_fix64", "%f: ptr, %t: i64, %sn: i64, %sd: i64, %fo: i32 signext, %af: i32 signext, %ex: i32 signext");
      Ext_C ("@__ada_tio_put_fix64_str", "%d: ptr, %n: i32 signext, %t: i64, %sn: i64, %sd: i64, %af: i32 signext, %ex: i32 signext");
      Ext_C ("@__ada_tio_get_fix64", "%f: ptr, %w: i32 signext, %sn: i64, %sd: i64, %lo: i64, %hi: i64", "i64");
      Ext_C ("@__ada_tio_get_fix64_str", "%s: ptr, %fi: i32 signext, %n: i32 signext, %lo: ptr, %sn: i64, %sd: i64, %mn: i64, %mx: i64", "i64");
      Ext_C ("@__ada_tio_put_enum", "%f: ptr, %lit: ptr, %w: i32 signext, %lc: i32 signext");
      Ext_C ("@__ada_tio_put_enum_str", "%d: ptr, %n: i32 signext, %lit: ptr, %lc: i32 signext");
      Ext_C ("@__ada_tio_get_enum", "%f: ptr, %tbl: ptr, %cnt: i32 signext, %isch: i32 signext", "i32", "signext");
      Ext_C ("@__ada_tio_get_enum_str", "%s: ptr, %fi: i32 signext, %n: i32 signext, %tbl: ptr, %cnt: i32 signext, %lo: ptr, %isch: i32 signext", "i32", "signext");
      Ext_C ("@__ada_bio_create", "%f: ptr, %k: i32 signext, %m: i32 signext, %np: ptr, %nl: i32 signext, %fp: ptr, %fl: i32 signext, %esz: i64");
      Ext_C ("@__ada_bio_open", "%f: ptr, %k: i32 signext, %m: i32 signext, %np: ptr, %nl: i32 signext, %fp: ptr, %fl: i32 signext, %esz: i64");
      Ext_C ("@__ada_seq_read", "%f: ptr, %it: ptr, %esz: i64");
      Ext_C ("@__ada_seq_write", "%f: ptr, %it: ptr, %esz: i64");
      Ext_C ("@__ada_seq_read_framed_nd", "%f: ptr, %it: ptr, %nd: i32 signext, %lens: ptr, %esz: i64");
      Ext_C ("@__ada_seq_write_framed_nd", "%f: ptr, %it: ptr, %nd: i32 signext, %lens: ptr, %esz: i64");
      Ext_C ("@__ada_seq_eof", "%f: ptr", "i8", "zeroext");
      Ext_C ("@__ada_dir_read", "%f: ptr, %it: ptr, %esz: i64, %fr: i64, %hp: i32 signext");
      Ext_C ("@__ada_dir_write", "%f: ptr, %it: ptr, %esz: i64, %to: i64, %hp: i32 signext");
      Ext_C ("@__ada_llio_send", "%dev: i32 signext, %dat: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_llio_recv", "%dev: i32 signext, %dat: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_dir_set_index", "%f: ptr, %to: i64");
      Ext_C ("@__ada_dir_index", "%f: ptr", "i32", "signext");
      Ext_C ("@__ada_dir_size", "%f: ptr", "i32", "signext");
      Ext_C ("@__ada_dir_eof", "%f: ptr", "i8", "zeroext");
      -- Chapter 9 Tasking Runtime (ada_rt_task.adb)
      Ext_C ("@__ada_global_master", Ret => "ptr", Attrs => "nounwind");
      Ext_C ("@__ada_task_self", Ret => "ptr", Attrs => "nounwind");
      Ext_C ("@__ada_master_enter", Ret => "ptr");
      Ext_C ("@__ada_master_activate", "%m: ptr");
      Ext_C ("@__ada_master_leave", "%m: ptr");
      Ext_C ("@__ada_master_abort_unactivated", "%m: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_master_mark", "%m: ptr", "ptr");
      Ext_C ("@__ada_master_activate_since", "%m: ptr, %mk: ptr");
      Ext_C ("@__ada_master_abort_since", "%m: ptr, %mk: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_master_set_display", "%m: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_display_get", Ret => "ptr", Attrs => "nounwind");
      Ext_C ("@__ada_display_push", "%nd: ptr, %k: ptr, %v: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_display_alloc_push", "%k: ptr, %sz: i64", "ptr");
      Ext_C ("@__ada_display_lookup", "%k: ptr", "ptr", "nounwind");
      Ext_C ("@__ada_display_pop_to", "%s: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_cal_add", "%t: i64, %d: i64", "i64");
      Ext_C ("@__ada_cal_sub_dur", "%t: i64, %d: i64", "i64");
      Ext_C ("@__ada_cal_sub_time", "%t1: i64, %t2: i64", "i64");
      Ext_C ("@__ada_task_create", "%m: ptr, %fn: ptr, %env: ptr, %ne: i32 signext", "ptr");
      Ext_C ("@__ada_task_create_and_activate", "%m: ptr, %fn: ptr, %env: ptr, %ne: i32 signext", "ptr");
      Ext_C ("@__ada_task_set_elab_flag", "%t: ptr, %f: ptr");
      Ext_C ("@__ada_task_set_group", "%t: ptr, %gid: i64");
      Ext_C ("@__ada_master_activate_group", "%m: ptr, %gid: i64");
      Ext_C ("@__ada_task_activated", "%t: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_task_activation_failed", "%t: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_task_abort", "%t: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_task_abort_list", "%ts: ptr, %n: i32 signext", Attrs => "nounwind");
      Ext_C ("@__ada_check_abort", Attrs => "nounwind");
      Ext_C ("@__ada_task_set_priority", "%t: ptr, %p: i32 signext", Attrs => "nounwind");
      Ext_C ("@__ada_set_main_priority", "%p: i32 signext", Attrs => "nounwind");
      Ext_C ("@__ada_get_active_master", Ret => "ptr", Attrs => "nounwind");
      Ext_C ("@__ada_set_active_master", "%m: ptr", "ptr", "nounwind");
      Ext_C ("@__ada_task_set_stack_size", "%t: ptr, %sz: i64", Attrs => "nounwind");
      Ext_C ("@__ada_task_completed", "%t: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_task_callable", "%t: ptr", "i8", "nounwind, zeroext");
      Ext_C ("@__ada_task_terminated", "%t: ptr", "i8", "nounwind, zeroext");
      Ext_C ("@__ada_entry_count", "%t: ptr, %ei: i32 signext", "i32", "nounwind, signext");
      Ext_C ("@__ada_delay", "%ns: i64", Attrs => "nounwind");
      Ext_C ("@__ada_entry_call", "%t: ptr, %ei: i32 signext, %pkt: ptr");
      Ext_C ("@__ada_entry_call_cond", "%t: ptr, %ei: i32 signext, %pkt: ptr", "i8", "zeroext");
      Ext_C ("@__ada_entry_call_timed", "%t: ptr, %ei: i32 signext, %pkt: ptr, %ns: i64", "i8", "zeroext");
      Ext_C ("@__ada_accept_begin", "%t: ptr, %ei: i32 signext, %pout: ptr", "ptr");
      Ext_C ("@__ada_accept_end", "%t: ptr, %c: ptr, %ex: ptr", Attrs => "nounwind");
      Ext_C ("@__ada_select_wait", "%t: ptr, %na: i32 signext, %ak: ptr, %ei: ptr, %dl: ptr, %he: i32 signext, %po: ptr, %co: ptr", "i32", "signext");
   end Ensure_Runtime_Externs;

   procedure Register_Task_Spec
     (Ctx          : Context;
      Task_Spec    : TREE;
      Parent_Subp  : Unsigned_32;
      Force_Rebind : Boolean := False)
   is
      TS  : constant TREE := Resolve_Type_Spec (Subst_Tree (Ctx, Task_Spec));
      TK  : Unsigned_32;
      TI  : Task_Info;
      Next_Slot : Natural := 0;
   begin
      if Is_Void_Tree (TS) or else KIND (TS) /= DN_TASK_SPEC then
         return;
      end if;
      TK := Tree_Key (TS);
      if Task_Maps.Contains (Ctx.Tasks, TK) then
         if not Force_Rebind then
            return;
         end if;
         if Length (Task_Maps.Element (Ctx.Tasks, TK).Inst_Tag) = 0
           or else A83_Strings.Eq (Task_Maps.Element (Ctx.Tasks, TK).Inst_Tag, Ctx.Gen_Inst_Tag)
         then
            return;
         end if;
      end if;
      -- Follow SM_DERIVED to root task spec so derived task types share their parent's task body & dynamic entry symbols
      declare
         Root_TS      : TREE := TS;
         Is_Der_TS    : Boolean := False;
         Root_Entries : U32_Vecs.Vector;
      begin
         for Step in 1 .. 16 loop
            exit when Is_Void_Tree (D (SM_DERIVED, Root_TS));
            declare
               Par : constant TREE := Resolve_Type_Spec (Subst_Tree (Ctx, D (SM_DERIVED, Root_TS)));
            begin
               exit when Is_Void_Tree (Par) or else KIND (Par) /= DN_TASK_SPEC or else Par = Root_TS;
               Root_TS := Par;
            end;
         end loop;
         if Root_TS /= TS then
            Is_Der_TS := True;
            Register_Task_Spec (Ctx, Root_TS, Parent_Subp, Force_Rebind => False);
            declare
               Root_TI : constant Task_Info := Task_Maps.Element (Ctx.Tasks, Tree_Key (Root_TS));
               RDS     : constant TREE := D (SM_DECL_S, Root_TS);
            begin
               TI.Body_Fn          := Root_TI.Body_Fn;
               TI.Parent_Subp      := Root_TI.Parent_Subp;
               TI.Needs_SL         := Root_TI.Needs_SL;
               TI.Elab_Flag        := Root_TI.Elab_Flag;
               TI.Elab_Is_Local    := Root_TI.Elab_Is_Local;
               TI.Elab_Is_Display  := Root_TI.Elab_Is_Display;
               TI.Elab_Owner       := Root_TI.Elab_Owner;
               TI.Elab_Cap_Slot    := Root_TI.Elab_Cap_Slot;
               TI.Elab_Fallback    := Root_TI.Elab_Fallback;
               TI.Has_Priority     := Root_TI.Has_Priority;
               TI.Priority         := Root_TI.Priority;
               TI.Storage_Size     := Root_TI.Storage_Size;
               TI.Storage_Size_Exp := Root_TI.Storage_Size_Exp;
               TI.Has_Dyn_Entries  := Root_TI.Has_Dyn_Entries;
               TI.Dyn_Entries_Sym  := Root_TI.Dyn_Entries_Sym;
               TI.Dyn_Entries_Exp  := Root_TI.Dyn_Entries_Exp;
               TI.Dyn_Is_Local     := Root_TI.Dyn_Is_Local;
               TI.Dyn_Owner        := Root_TI.Dyn_Owner;
               TI.Dyn_Cap_Slot     := Root_TI.Dyn_Cap_Slot;
               TI.Dyn_Local_Reg    := Root_TI.Dyn_Local_Reg;
               TI.Num_Entries      := Root_TI.Num_Entries;
               if not Is_Void_Tree (RDS) then
                  declare
                     RL : SEQ_TYPE := LIST (RDS);
                     RI : TREE;
                  begin
                     while not IS_EMPTY (RL) loop
                        POP (RL, RI);
                        if KIND (RI) = DN_SUBPROG_ENTRY_DECL then
                           U32_Vecs.Append (Root_Entries, Tree_Key (Canonical_Def (D (AS_SOURCE_NAME, RI))));
                        end if;
                     end loop;
                  end;
               end if;
            end;
         else
            declare
               Src         : constant TREE := D (XD_SOURCE_NAME, TS);
               Nm_U        : Unbounded_String;
               Is_Sep_Task : Boolean;
               -- P6-W7.7: Tasks inside `declare` blocks (DN_BLOCK_MASTER / DN_BLOCK_LOOP_ID) can never be
               -- separate subunits (LRM 10.2(2)) and share Qualified_Ada_Name across sibling blocks!
               function Has_Block_Ancestor (N : TREE) return Boolean is
                  Cur : TREE := N;
               begin
                  for Step in 1 .. 16 loop
                     exit when Is_Void_Tree (Cur) or else KIND (Cur) not in CLASS_SOURCE_NAME;
                     declare
                        Reg : constant TREE := D (XD_REGION, Cur);
                     begin
                        exit when Is_Void_Tree (Reg);
                        if (KIND (Reg) = DN_BLOCK_MASTER or else KIND (Reg) = DN_BLOCK_LOOP_ID) then
                           return True;
                        end if;
                        Cur := Reg;
                     end;
                  end loop;
                  return False;
               end Has_Block_Ancestor;
            begin
               if not Is_Void_Tree (Src) then
                  Nm_U := To_Unbounded_String (Qualified_Ada_Name (Src));
               else
                  Nm_U := To_Unbounded_String ("task");
               end if;
               Is_Sep_Task :=
                 Length (Ctx.Gen_Inst_Tag) = 0 and then not Ctx.In_Gen_Body
                 and then not Has_Block_Ancestor (Src)
                 and then (not Is_Void_Tree (D (XD_STUB, TS))
                           or else Ctx.Has_Stubs or else Ctx.In_Subunit);
               declare
                  Nm : constant String := To_String (Nm_U);
               begin
                  if Length (Ctx.Gen_Export_Pfx) > 0 and then Parent_Subp = 0
                    and then not Is_Void_Tree (Src) and then not Is_Library_Level (Src)
                  then
                     -- H19: Exported outer library generic body-local task type/object
                     TI.Body_Fn := To_Unbounded_String ("@ada_task_gb__" & To_String (Ctx.Gen_Export_Pfx) & Nm);
                     if Ctx.Enable_Checks then
                        TI.Elab_Flag := To_Unbounded_String ("@ada_telab_gb__" & To_String (Ctx.Gen_Export_Pfx) & Nm);
                     end if;
                  elsif not Is_Void_Tree (Src) and then (Is_Library_Level (Src) or else Is_Sep_Task) then
                     TI.Body_Fn := To_Unbounded_String ("@ada_task__" & Nm);
                     if Ctx.Enable_Checks then
                        TI.Elab_Flag       := To_Unbounded_String ("@ada_telab__" & Nm);
                        TI.Elab_Is_Display := not Is_Library_Level (Src);
                     end if;
                  else
                     TI.Body_Fn := To_Unbounded_String ("@ada_task__" & Nm & "_" & Tree_Key_Str (TS) & To_String (Ctx.Gen_Inst_Tag));
                  end if;
               end;
               TI.Parent_Subp := Parent_Subp;
            end;
         end if;
      -- Walk SM_DECL_S for entries and entry families
      declare
         DS        : constant TREE := D (SM_DECL_S, TS);
         Entry_Ord : Natural := 0;
      begin
         if not Is_Void_Tree (DS) then
            declare
               DL : SEQ_TYPE := LIST (DS);
               It : TREE;
            begin
               while not IS_EMPTY (DL) loop
                  POP (DL, It);
                  if KIND (It) = DN_PRAGMA then
                     declare
                        PID : constant TREE := D (AS_USED_NAME_ID, It);
                        PAS : constant TREE := D (AS_GENERAL_ASSOC_S, It);
                     begin
                        if not TI.Has_Priority
                          and then not Is_Void_Tree (PID) and then Sym_Name (PID) = "PRIORITY"
                          and then not Is_Void_Tree (PAS) and then not IS_EMPTY (LIST (PAS))
                          and then IS_EMPTY (TAIL (LIST (PAS)))
                        then
                           declare
                              A1 : TREE := HEAD (LIST (PAS));
                              SV : TREE;
                           begin
                              if KIND (A1) = DN_ASSOC then
                                 A1 := D (AS_EXP, A1);
                              end if;
                              SV := Safe_SM_Value (A1);
                              if Has_Static_Val (SV) and then KIND (SV) = DN_NUM_VAL then
                                 declare
                                    PV : constant Integer_64 := Eval_Int64 (SV);
                                 begin
                                    if PV >= 0 and then PV <= 10 then
                                       TI.Has_Priority := True;
                                       TI.Priority := Integer (PV);
                                    end if;
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  elsif KIND (It) = DN_SUBPROG_ENTRY_DECL then
                     declare
                        EID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, It));
                        Hdr : constant TREE := D (AS_HEADER, It);
                        EK  : constant Unsigned_32 := Tree_Key (EID);
                        EI  : Entry_Info;
                     begin
                        EI.Task_Key     := TK;
                        EI.Base_Idx     := Next_Slot;
                        EI.Entry_Header := Hdr;
                        -- P3-6.10: Record interrupt entry address clause if present (LRM 13.5.1)
                        if not Is_Void_Tree (D (SM_ADDRESS, EID)) then
                           EI.Has_Address := True;
                           EI.Addr_Exp    := D (SM_ADDRESS, EID);
                        end if;
                        -- Check for entry family discrete range
                        if not Is_Void_Tree (Hdr) and then KIND (Hdr) = DN_ENTRY
                          and then not Is_Void_Tree (D (AS_DISCRETE_RANGE, Hdr))
                        then
                           declare
                              DR : constant TREE := D (AS_DISCRETE_RANGE, Hdr);
                              St : Boolean := False;
                              Lo, Hi : Integer_64 := 0;
                           begin
                              EI.Is_Family := True;
                              EI.Fam_DR    := DR;
                              if KIND (DR) = DN_RANGE then
                                 Get_Range_Bounds (DR, Lo => Lo, Hi => Hi, Valid => St);
                              elsif KIND (DR) = DN_DISCRETE_SUBTYPE then
                                 declare
                                    SI_N : constant TREE := D (AS_SUBTYPE_INDICATION, DR);
                                    C_N  : TREE := CONST_VOID;
                                 begin
                                    if KIND (SI_N) = DN_SUBTYPE_INDICATION then
                                       C_N := D (AS_CONSTRAINT, SI_N);
                                    end if;
                                    if not Is_Void_Tree (C_N) and then KIND (C_N) = DN_RANGE then
                                       Get_Range_Bounds (C_N, Lo => Lo, Hi => Hi, Valid => St);
                                    elsif not Is_Void_Tree (C_N) and then KIND (C_N) = DN_RANGE_ATTRIBUTE then
                                       St := False;
                                    elsif KIND (SI_N) = DN_SUBTYPE_INDICATION then
                                       Get_Discrete_Bounds (Subst_Tree (Ctx, D (SM_TYPE_SPEC, Get_Name_Defn (D (AS_NAME, SI_N)))), St, Lo, Hi);
                                    else
                                       Get_Discrete_Bounds (Subst_Tree (Ctx, D (SM_TYPE_SPEC, Get_Name_Defn (SI_N))), St, Lo, Hi);
                                    end if;
                                 end;
                              elsif KIND (DR) = DN_RANGE_ATTRIBUTE then
                                 St := False;
                              end if;
                              EI.Fam_Is_Static := St;
                              if St and then Hi < Lo then
                                 EI.Fam_Lo := Lo;
                                 EI.Fam_Hi := Hi;
                              elsif St and then Hi >= Lo
                                and then (U64_Mod (Hi) - U64_Mod (Lo)) < To_U64 (1_000_000)
                              then
                                 EI.Fam_Lo := Lo;
                                 EI.Fam_Hi := Hi;
                                 Next_Slot := Next_Slot + Natural (To_I64 ((U64_Mod (Hi) - U64_Mod (Lo)) + U64_One));
                              else
                                 EI.Fam_Is_Static := False;
                                 TI.Has_Dyn_Entries := True;
                                 EI.Fam_Lo := 0;
                                 EI.Fam_Hi := 63;
                                 Next_Slot := Next_Slot + 64;
                              end if;
                           end;
                        else
                           Next_Slot := Next_Slot + 1;
                        end if;
                        if Is_Der_TS and then Entry_Ord < Natural (U32_Vecs.Length (Root_Entries))
                          and then Entry_Maps.Contains (Ctx.Entries, U32_Vecs.Element (Root_Entries, Entry_Ord))
                        then
                           declare
                              REI : constant Entry_Info := Entry_Maps.Element (Ctx.Entries, U32_Vecs.Element (Root_Entries, Entry_Ord));
                           begin
                              EI.Base_Idx      := REI.Base_Idx;
                              EI.Fam_Is_Static := REI.Fam_Is_Static;
                              EI.Fam_Lo        := REI.Fam_Lo;
                              EI.Fam_Hi        := REI.Fam_Hi;
                              EI.Fam_Base_Sym  := REI.Fam_Base_Sym;
                              EI.Fam_Lo_Sym    := REI.Fam_Lo_Sym;
                              EI.Fam_Hi_Sym    := REI.Fam_Hi_Sym;
                              EI.Fam_Exported  := REI.Fam_Exported;
                              EI.Fam_Is_Local  := REI.Fam_Is_Local;
                              EI.Fam_Owner     := REI.Fam_Owner;
                              EI.Fam_Cap_Slot  := REI.Fam_Cap_Slot;
                              EI.Fam_Local_Reg := REI.Fam_Local_Reg;
                           end;
                        elsif TI.Has_Dyn_Entries then
                           declare
                              Src_T  : constant TREE := D (XD_SOURCE_NAME, TS);
                              Is_Lib : constant Boolean := not Is_Void_Tree (Src_T) and then Is_Library_Level (Src_T);
                              EQName : constant String := Qualified_Ada_Name (EID) & "__" & Img (EI.Base_Idx);
                           begin
                              if Is_Lib then
                                 EI.Fam_Exported := True;
                                 EI.Fam_Base_Sym := To_Unbounded_String ("@ada_efb__" & EQName);
                                 if EI.Is_Family and then not EI.Fam_Is_Static then
                                    EI.Fam_Lo_Sym := To_Unbounded_String ("@ada_efl__" & EQName);
                                    EI.Fam_Hi_Sym := To_Unbounded_String ("@ada_efh__" & EQName);
                                 end if;
                                 if Length (TI.Dyn_Entries_Sym) = 0 then
                                    TI.Dyn_Entries_Sym := To_Unbounded_String ("@ada_efn__" & Qualified_Ada_Name (Src_T));
                                    TI.Dyn_Entries_Exp := True;
                                 end if;
                              else
                                 EI.Fam_Base_Sym := To_Unbounded_String ("@ada_efb_" & Tree_Key_Str (EID) & To_String (Ctx.Gen_Inst_Tag));
                                 if EI.Is_Family and then not EI.Fam_Is_Static then
                                    EI.Fam_Lo_Sym := To_Unbounded_String ("@ada_efl_" & Tree_Key_Str (EID) & To_String (Ctx.Gen_Inst_Tag));
                                    EI.Fam_Hi_Sym := To_Unbounded_String ("@ada_efh_" & Tree_Key_Str (EID) & To_String (Ctx.Gen_Inst_Tag));
                                 end if;
                                 if Length (TI.Dyn_Entries_Sym) = 0 then
                                    TI.Dyn_Entries_Sym := To_Unbounded_String ("@ada_efn_" & Tree_Key_Str (TS) & To_String (Ctx.Gen_Inst_Tag));
                                 end if;
                              end if;
                           end;
                        end if;
                        Entry_Ord := Entry_Ord + 1;

                        -- Build PIR parameter packet struct type for entry formal parameters
                        if not Is_Void_Tree (Hdr) and then not Is_Void_Tree (D (AS_PARAM_S, Hdr)) then
                           declare
                              PL     : SEQ_TYPE := LIST (D (AS_PARAM_S, Hdr));
                              P      : TREE;
                              Fields : Unbounded_String;
                              FCnt   : Natural := 0;
                           begin
                              while not IS_EMPTY (PL) loop
                                 POP (PL, P);
                                 declare
                                    Mode : constant NODE_NAME := KIND (P);
                                    NS   : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, P));
                                    PID  : TREE;
                                 begin
                                    while not IS_EMPTY (NS) loop
                                       POP (NS, PID);
                                       declare
                                          PT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, PID));
                                          PTI : constant Type_Info := Get_Type_Info (Ctx, PT);
                                       begin
                                          if FCnt > 0 then Append (Fields, ", "); end if;
                                          if PTI.Kind = TK_Unconstrained_Array
                                            or else (PTI.Kind = TK_Constrained_Array and then PTI.Is_Dynamic)
                                          then
                                             Append (Fields, "ptr");
                                             for D_I in 1 .. Max_Nat (1, Min_Nat (PTI.NDims, Max_Array_Dims)) loop
                                                Append (Fields, ", i64, i64");
                                             end loop;
                                          elsif PTI.Kind /= TK_Scalar then
                                             Append (Fields, "ptr");
                                             if Needs_Constrained_Param (Ctx, PT, Mode) then
                                                Append (Fields, ", i8");
                                             end if;
                                          else
                                             -- Copy-in / copy-out value slot in packet for ALL scalar params (in, out, in out)
                                             Append (Fields, To_String (PTI.Pir_Type));
                                          end if;
                                          FCnt := FCnt + 1;
                                       end;
                                    end loop;
                                 end;
                              end loop;
                              if FCnt > 0 then
                                 declare
                                    PSym : constant String := "@__ada_ep_" & Tree_Key_Str (EID) & To_String (Ctx.Gen_Inst_Tag);
                                 begin
                                    Add_Type_Decl (Ctx.E, Format_Agg_Type (PSym, "struct", To_String (Fields)));
                                    EI.Pkt_Type   := To_Unbounded_String (PSym);
                                    EI.Has_Params := True;
                                 end;
                              end if;
                           end;
                        end if;
                        Entry_Maps.Include (Ctx.Entries, EK, EI);
                     end;
                  end if;
               end loop;
            end;
         end if;
      end;
      if not Is_Der_TS then
         TI.Num_Entries := Max_Nat (1, Next_Slot);
      end if;
      end;
      declare
         SS_E : TREE := D (SM_STORAGE_SIZE, TS);
      begin
         if not Is_Void_Tree (SS_E) then
            declare
               SV : constant TREE := Safe_SM_Value (SS_E);
            begin
               if Has_Static_Val (SV) then
                  TI.Storage_Size := Eval_Int64 (SV);
               else
                  TI.Storage_Size_Exp := SS_E;
               end if;
            end;
         end if;
      end;
      TI.Inst_Tag    := Ctx.Gen_Inst_Tag;
      Task_Maps.Include (Ctx.Tasks, TK, TI);
   end Register_Task_Spec;

   procedure Walk_Static_Link
     (Ctx           : Context;
      Target_Owner  : Unsigned_32;
      Hoist_Entry   : Boolean;
      Found         : out Boolean;
      Frame_Ptr     : out Unbounded_String;
      Frame_Type    : out Unbounded_String;
      Require_Frame : Boolean := True);

   function Emit_Enclosing_Task_Self_By_Key
     (Ctx       : Context;
      Target_TK : Unsigned_32) return String
   is
   begin
      if Target_TK /= 0 and then Target_TK = Ctx.Cur_Subp_Key and then Length (Ctx.Cur_Task_Reg) > 0 then
         return To_String (Ctx.Cur_Task_Reg);
      end if;
      if Target_TK /= 0 and then Length (Ctx.Cur_SL_Reg) > 0 then
         declare
            Found       : Boolean;
            F_Ptr, F_Ty : Unbounded_String;
         begin
            Walk_Static_Link (Ctx, Target_TK, Hoist_Entry => False, Found => Found, Frame_Ptr => F_Ptr, Frame_Type => F_Ty);
            if Found then
               declare
                  SP : constant String := Next_Reg (Ctx.E, "etsp");
                  SV : constant String := Next_Reg (Ctx.E, "etsv");
               begin
                  Emit_Inst (Ctx.E, SP & " = field_ptr " & To_String (F_Ty) & ", " & To_String (F_Ptr) & ", 1");
                  Emit_Inst (Ctx.E, SV & " = load.ptr " & SP & ", align " & Al_Ptr (Ctx));
                  return SV;
               end;
            end if;
         end;
      end if;
      if Length (Ctx.Cur_Task_Reg) > 0 and then Target_TK = 0 then
         return To_String (Ctx.Cur_Task_Reg);
      end if;
      declare
         R : constant String := Next_Reg (Ctx.E, "tself");
      begin
         Emit_Inst (Ctx.E, R & " = call @__ada_task_self()");
         return R;
      end;
   end Emit_Enclosing_Task_Self_By_Key;

   function Get_Arr_Desc_Type (Ctx : Context; NDims : Natural) return String is
      ND     : constant Natural := Max_Nat (1, Min_Nat (NDims, Max_Array_Dims));
      Name   : constant String := "@__ada_arr_desc_" & Img (ND);
      Fields : Unbounded_String := To_Unbounded_String ("ptr");
   begin
      for I in 1 .. ND loop
         Append (Fields, ", i64, i64");
      end loop;
      Add_Type_Decl (Ctx.E, Format_Agg_Type (Name, "struct", To_String (Fields)));
      return Name;
   end Get_Arr_Desc_Type;

   procedure Scan_Readonly_Body_Vars (Ctx : Context; Block_Node : TREE) is
      Cands   : U32_Sets.Set;
      Mutated : U32_Sets.Set;
      Item_S  : TREE;

      procedure Mark_Name_Mutated (N : TREE) is
         Cur : TREE := N;
      begin
         while not Is_Void_Tree (Cur) loop
            case KIND (Cur) is
               when DN_PARENTHESIZED | DN_CONVERSION =>
                  Cur := D (AS_EXP, Cur);
               when DN_INDEXED | DN_SLICE | DN_SELECTED | DN_ALL =>
                  Cur := D (AS_NAME, Cur);
               when DN_USED_OBJECT_ID | DN_USED_NAME_ID =>
                  declare
                     Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Cur)));
                  begin
                     if not Is_Void_Tree (Def) and then U32_Sets.Contains (Cands, Tree_Key (Def)) then
                        U32_Sets.Include (Mutated, Tree_Key (Def));
                     end if;
                  end;
                  return;
               when others =>
                  return;
            end case;
         end loop;
      end Mark_Name_Mutated;

      procedure Mark_All_In_Tree (N : TREE) is
         K : NODE_NAME;
      begin
         if Is_Void_Tree (N) or else N.TPG <= 0 or else N.TLN = 0 then
            return;
         end if;
         K := KIND (N);
         if K not in CLASS_ALL_SOURCE then
            return;
         end if;
         if K = DN_USED_OBJECT_ID or else K = DN_USED_NAME_ID then
            declare
               Def : constant TREE := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, N)));
            begin
               if not Is_Void_Tree (Def) and then U32_Sets.Contains (Cands, Tree_Key (Def)) then
                  U32_Sets.Include (Mutated, Tree_Key (Def));
               end if;
            end;
            return;
         end if;
         if ARITY (N) = ARBITRARY then
            declare
               L  : SEQ_TYPE := LIST (N);
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  Mark_All_In_Tree (It);
               end loop;
            end;
         else
            for I in 1 .. ARITIES'Pos (ARITY (N)) loop
               Mark_All_In_Tree (DABS (I, N));
            end loop;
         end if;
      end Mark_All_In_Tree;

      procedure Walk_Body (N : TREE) is
         K : NODE_NAME;
      begin
         if Is_Void_Tree (N) or else N.TPG <= 0 or else N.TLN = 0 then
            return;
         end if;
         K := KIND (N);
         if K not in CLASS_ALL_SOURCE then
            return;
         end if;
         if K = DN_ASSIGN then
            Mark_Name_Mutated (D (AS_NAME, N));
            Walk_Body (D (AS_NAME, N));
            Walk_Body (D (AS_EXP, N));
            return;
         elsif K = DN_RENAMES_OBJ_DECL then
            Mark_All_In_Tree (D (AS_NAME, N));
            return;
         elsif K = DN_ADDRESS then
            Mark_All_In_Tree (N);
            return;
         elsif K = DN_ATTRIBUTE then
            declare
               AN : constant TREE := D (AS_USED_NAME_ID, N);
            begin
               if not Is_Void_Tree (AN) and then Sym_Name (AN) = "ADDRESS" then
                  Mark_Name_Mutated (D (AS_NAME, N));
               end if;
            end;
         elsif K = DN_PROCEDURE_CALL or else K = DN_FUNCTION_CALL or else K = DN_ENTRY_CALL then
            declare
               Des   : constant TREE := D (AS_NAME, N);
               Def   : TREE := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (Des)));
               AttrR : TREE := CONST_VOID;
               SpecN : TREE := CONST_VOID;
               AL_N  : TREE := D (SM_NORMALIZED_PARAM_S, N);
               Handled_Call : Boolean := False;
            begin
               if Is_Void_Tree (AL_N) then
                  AL_N := D (AS_GENERAL_ASSOC_S, N);
               end if;
               if not Is_Void_Tree (Def) then
                  Unwrap_Subp_Def (Ctx, Def, AttrR);
                  if KIND (Def) = DN_BLTN_OPERATOR_ID or else not Is_Void_Tree (AttrR) then
                     Handled_Call := True;
                  elsif KIND (Def) = DN_PROCEDURE_ID or else KIND (Def) = DN_FUNCTION_ID
                    or else KIND (Def) = DN_OPERATOR_ID or else KIND (Def) = DN_ENTRY_ID
                  then
                     SpecN := D (SM_SPEC, Def);
                     if not Is_Void_Tree (SpecN) and then not Is_Void_Tree (D (AS_PARAM_S, SpecN))
                       and then not Is_Void_Tree (AL_N)
                     then
                        declare
                           FL : SEQ_TYPE := LIST (D (AS_PARAM_S, SpecN));
                           AL : SEQ_TYPE := LIST (AL_N);
                           FP : TREE;
                        begin
                           while not IS_EMPTY (FL) loop
                              POP (FL, FP);
                              declare
                                 Mode : constant NODE_NAME := KIND (FP);
                                 FNS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, FP));
                                 FID  : TREE;
                                 Act  : TREE;
                              begin
                                 while not IS_EMPTY (FNS) loop
                                    POP (FNS, FID);
                                    if not IS_EMPTY (AL) then
                                       POP (AL, Act);
                                       if KIND (Act) = DN_ASSOC or else KIND (Act) = DN_NAMED then
                                          Act := D (AS_EXP, Act);
                                       end if;
                                       if Mode /= DN_IN then
                                          Mark_Name_Mutated (Act);
                                       end if;
                                       Walk_Body (Act);
                                    end if;
                                 end loop;
                              end;
                           end loop;
                           Handled_Call := True;
                        end;
                     end if;
                  end if;
               end if;
               if Handled_Call then
                  if Is_Void_Tree (SpecN) and then not Is_Void_Tree (AL_N) then
                     Walk_Body (AL_N);
                  end if;
                  Walk_Body (Des);
                  return;
               else
                  -- Unknown/generic/formal call: conservatively mark all referenced candidates mutated
                  Mark_All_In_Tree (N);
                  return;
               end if;
            end;
         elsif K = DN_STUB or else K = DN_INSTANTIATION or else K = DN_GENERIC_DECL then
            -- Conservative: separate subunits / nested generics may mutate body variables
            Mark_All_In_Tree (N);
            return;
         end if;
         if ARITY (N) = ARBITRARY then
            declare
               L  : SEQ_TYPE := LIST (N);
               It : TREE;
            begin
               while not IS_EMPTY (L) loop
                  POP (L, It);
                  Walk_Body (It);
               end loop;
            end;
         else
            for I in 1 .. ARITIES'Pos (ARITY (N)) loop
               Walk_Body (DABS (I, N));
            end loop;
         end if;
      end Walk_Body;
   begin
      if Is_Void_Tree (Block_Node) or else KIND (Block_Node) /= DN_BLOCK_BODY then
         return;
      end if;
      Item_S := D (AS_ITEM_S, Block_Node);
      if Is_Void_Tree (Item_S) then
         return;
      end if;
      -- Collect top-level private variable declarations in Block_Node with an initializer
      declare
         L    : SEQ_TYPE := LIST (Item_S);
         Item : TREE;
      begin
         while not IS_EMPTY (L) loop
            POP (L, Item);
            if KIND (Item) = DN_VARIABLE_DECL and then not Is_Void_Tree (D (AS_EXP, Item)) then
               declare
                  NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, Item));
                  VID : TREE;
               begin
                  while not IS_EMPTY (NS) loop
                     POP (NS, VID);
                     declare
                        Can_V : constant TREE := Canonical_Def (VID);
                     begin
                        if not Is_Void_Tree (Can_V)
                          and then Is_Void_Tree (D (SM_ADDRESS, VID))
                          and then Is_Void_Tree (D (SM_ADDRESS, Can_V))
                        then
                           U32_Sets.Include (Cands, Tree_Key (Can_V));
                        end if;
                     end;
                  end loop;
               end;
            elsif KIND (Item) = DN_STUB then
               -- Separate subunit could mutate any body variable
               return;
            end if;
         end loop;
      end;
      if U32_Sets.Is_Empty (Cands) then
         return;
      end if;
      Walk_Body (Item_S);
      Walk_Body (D (AS_STM_S, Block_Node));
      Walk_Body (D (AS_ALTERNATIVE_S, Block_Node));
      declare
         C : U32_Sets.Cursor := U32_Sets.First (Cands);
      begin
         while U32_Sets.Has_Element (C) loop
            declare
               K : constant Unsigned_32 := U32_Sets.Element (C);
            begin
               if not U32_Sets.Contains (Mutated, K) then
                  U32_Sets.Include (Ctx.Readonly_Vars, K);
               end if;
            end;
            U32_Sets.Next (C);
         end loop;
      end;
   end Scan_Readonly_Body_Vars;

   function Elem_Storage_Size (Ctx : Context; ETI : Type_Info) return Natural is
   begin
      if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then
         return Target_Arr_Desc_Size_ND (Ctx, ETI.NDims);
      end if;
      return Max_Nat (1, Align_Up (ETI.Byte_Size, Max_Nat (1, ETI.Align)));
   end Elem_Storage_Size;

   function Elem_Storage_Align (Ctx : Context; ETI : Type_Info) return Natural is
   begin
      if ETI.Kind = TK_Constrained_Array and then ETI.Is_Dynamic then
         return Target_Arr_Desc_Align (Ctx);
      end if;
      return Max_Nat (1, ETI.Align);
   end Elem_Storage_Align;

   function Elem_Storage_Pir_Type
     (Ctx        : Context;
      TI         : Type_Info;
      Exact_Dims : Boolean := False) return String
   is
      pragma Unreferenced (Exact_Dims);
   begin
      if TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic then
         return Get_Arr_Desc_Type (Ctx, TI.NDims);
      end if;
      return To_String (TI.Pir_Type);
   end Elem_Storage_Pir_Type;

   procedure Ensure_Std_Exc_Extern (Ctx : Context; Sym : String) is
   begin
      Add_Global_Decl (Ctx.E, Sym, Format_Extern_Data (Sym, "i8", 1, Read_Only => True));
   end Ensure_Std_Exc_Extern;

   function Constraint_Error_Tag (Ctx : Context) return String is
   begin
      Ensure_Std_Exc_Extern (Ctx, "@__ada_exc_constraint_error");
      return "@__ada_exc_constraint_error";
   end Constraint_Error_Tag;

   function Program_Error_Tag (Ctx : Context) return String is
   begin
      Ensure_Std_Exc_Extern (Ctx, "@__ada_exc_program_error");
      return "@__ada_exc_program_error";
   end Program_Error_Tag;

   function Storage_Error_Tag (Ctx : Context) return String is
   begin
      Ensure_Std_Exc_Extern (Ctx, "@__ada_exc_storage_error");
      return "@__ada_exc_storage_error";
   end Storage_Error_Tag;

   function Get_Exc_Tag (Ctx : Context; Exc_Id : TREE) return String is
      Can  : constant TREE := Canonical_Exc (Subst_Tree (Ctx, Canonical_Exc (Subst_Tree (Ctx, Exc_Id))));
      Key  : constant Unsigned_32 := Tree_Key (Can);
      Name : constant String := Sym_Name (Can);
      Pkg  : constant String := Enclosing_Package_Name (Can);
   begin
      if Is_Void_Tree (Can) then
         return Constraint_Error_Tag (Ctx);
      end if;
      if U32_Str_Maps.Contains (Ctx.Gen_Local_Exc_Tags, Key) then
         return To_String (U32_Str_Maps.Element (Ctx.Gen_Local_Exc_Tags, Key));
      end if;
      -- Standard / predefined library exceptions (must be inside predefined STANDARD, not user PACKAGE STANDARD! c86003a)
      if ((Pkg = "STANDARD" and then KIND (Can) in CLASS_SOURCE_NAME
             and then Is_Predefined_Standard_Pkg (D (XD_REGION, Can)))
          or else (Pkg = "" and then Is_Library_Level (Can)))
      then
         if Name = "CONSTRAINT_ERROR" then
            return Constraint_Error_Tag (Ctx);
         elsif Name = "NUMERIC_ERROR" then
            -- ACVC 1.11 (cb2004a): keep NUMERIC_ERROR distinct on explicit raise/catch
            -- while arithmetic checks raise CONSTRAINT_ERROR per AI-00387.
            Ensure_Std_Exc_Extern (Ctx, "@__ada_exc_numeric_error");
            return "@__ada_exc_numeric_error";
         elsif Name = "PROGRAM_ERROR" then
            return Program_Error_Tag (Ctx);
         elsif Name = "STORAGE_ERROR" then
            return Storage_Error_Tag (Ctx);
         elsif Name = "TASKING_ERROR" then
            Ensure_Std_Exc_Extern (Ctx, "@__ada_exc_tasking_error");
            return "@__ada_exc_tasking_error";
         end if;
      elsif KIND (Can) in CLASS_SOURCE_NAME
        and then (Is_Predefined_Top_Pkg (D (XD_REGION, Can), "IO_EXCEPTIONS")
                  or else (Name = "TIME_ERROR"
                           and then Is_Predefined_Top_Pkg (D (XD_REGION, Can), "CALENDAR")))
      then
         -- P6-W7.8: Only top-level predefined IO_EXCEPTIONS / CALENDAR alias to runtime exception tags!
         declare
            S : constant String := "@__ada_exc_" & Lower_Name (Name);
         begin
            Ensure_Std_Exc_Extern (Ctx, S);
            return S;
         end;
      end if;

      if U32_Str_Maps.Contains (Ctx.Exc_Tags, Key) then
         return To_String (U32_Str_Maps.Element (Ctx.Exc_Tags, Key));
      end if;

      -- Generic-local exception (check BEFORE In_Subunit so generic-local exceptions
      -- instantiated inside separate subunits keep unique per-instance tags, while
      -- ancestor exceptions of the subunit still fall through to the extern path):
      if not Is_Library_Level (Can) and then Length (Ctx.Gen_Inst_Tag) > 0 and then Ctx.In_Gen_Body then
         declare
            R_Cur  : TREE := CONST_VOID;
            In_Gen : Boolean := False;
         begin
            if KIND (Can) in CLASS_SOURCE_NAME then
               R_Cur := D (XD_REGION, Can);
            end if;
            for Step in 1 .. 16 loop
               exit when Is_Void_Tree (R_Cur) or else KIND (R_Cur) not in CLASS_SOURCE_NAME;
               if KIND (R_Cur) = DN_GENERIC_ID
                 or else ((KIND (R_Cur) = DN_PACKAGE_ID or else KIND (R_Cur) = DN_PROCEDURE_ID or else KIND (R_Cur) = DN_FUNCTION_ID)
                          and then Tree_Maps.Contains (Ctx.Generic_Subst, Tree_Key (R_Cur)))
               then
                  In_Gen := True;
                  exit;
               end if;
               R_Cur := D (XD_REGION, R_Cur);
            end loop;
            if In_Gen or else not Ctx.In_Subunit then
               declare
                  QName : constant String := Qualified_Ada_Name (Can);
                  Sym   : constant String := "@__ada_exc_" & QName & "_" & Tree_Key_Str (Can) & To_String (Ctx.Gen_Inst_Tag);
               begin
                  Add_Data_Decl (Ctx.E, Sym,
                    Format_Rodata_Bytes ("", Sym, """" & Escape_Pir_String (Name) & "\0""", 1));
                  U32_Str_Maps.Include (Ctx.Gen_Local_Exc_Tags, Key, To_Unbounded_String (Sym));
                  return Sym;
               end;
            end if;
         end;
      end if;

      -- Library-level user exception or ancestor exception accessed from a subunit: reference via extern symbol
      if Is_Library_Level (Can) or else Ctx.In_Subunit then
         declare
            Sym : constant String := "@__ada_exc__" & Qualified_Ada_Name (Can);
         begin
            Ensure_Std_Exc_Extern (Ctx, Sym);
            U32_Str_Maps.Include (Ctx.Exc_Tags, Key, To_Unbounded_String (Sym));
            return Sym;
         end;
      end if;

      declare
         QName : constant String := Qualified_Ada_Name (Can);
         Sym   : constant String := "@__ada_exc_" & QName & "_" & Tree_Key_Str (Can);
      begin
         Add_Data_Decl (Ctx.E, Sym,
           Format_Rodata_Bytes ("", Sym, """" & Escape_Pir_String (Name) & "\0""", 1));
         U32_Str_Maps.Include (Ctx.Exc_Tags, Key, To_Unbounded_String (Sym));
         return Sym;
      end;
   end Get_Exc_Tag;

   -- Build PIR struct type for a record (including discriminants and optional variant part)
   function Min_Bytes_From_SM_Size (T : TREE) return Natural is
      Sz_A : TREE := CONST_VOID;
   begin
      if not Is_Void_Tree (T) and then KIND (T) in CLASS_UNCONSTRAINED then
         Sz_A := D (SM_SIZE, T);
      end if;
      if Has_Static_Val (Sz_A) then
         declare
            SB : constant Integer_64 := Eval_Int64 (Sz_A);
         begin
            if SB > 0 and then SB < 8_000_000 then
               return Natural ((SB + 7) / 8);
            end if;
         end;
      end if;
      return 0;
   end Min_Bytes_From_SM_Size;

   function Build_Record_Type (Ctx : Context; Rec_Spec : TREE) return Type_Info is
      Base_Rec : constant TREE := Subst_Base_Type (Ctx, Rec_Spec);
      Key      : constant Unsigned_32 := Tree_Key (Base_Rec);
      TName    : constant String :=
        "@ada_rec_" & Tree_Key_Str (Base_Rec) &
        A83_Strings.Sel_Str (not Tree_Maps.Is_Empty (Ctx.Generic_Subst), To_String (Ctx.Gen_Inst_Tag), "");
      Info     : Type_Info;
      Fields_S : Unbounded_String;
      FIdx     : Natural := 0;
      Offset   : Natural := 0;
      Max_Al   : Natural := 1;

      generic
         with procedure Visit (CID : TREE);
      procedure For_Each_Decl_Comp (DS : TREE);

      procedure For_Each_Decl_Comp (DS : TREE) is
         DL : SEQ_TYPE;
         DD : TREE;
      begin
         if Is_Void_Tree (DS) then
            return;
         end if;
         DL := LIST (DS);
         while not IS_EMPTY (DL) loop
            POP (DL, DD);
            if (KIND (DD) = DN_DSCRMT_DECL or else KIND (DD) = DN_VARIABLE_DECL) then
               declare
                  NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                  CID : TREE;
               begin
                  while not IS_EMPTY (NS) loop
                     POP (NS, CID);
                     Visit (CID);
                  end loop;
               end;
            end if;
         end loop;
      end For_Each_Decl_Comp;

      generic
         with procedure Visit (CID : TREE);
      procedure For_Each_Record_Comp (CL : TREE; Include_Discs : Boolean := False);

      procedure For_Each_Record_Comp (CL : TREE; Include_Discs : Boolean := False) is
         procedure Walk_Decls is new For_Each_Decl_Comp (Visit);
         procedure Walk_CL (CL_N : TREE) is
            VP : TREE;
         begin
            if Is_Void_Tree (CL_N) or else KIND (CL_N) /= DN_COMP_LIST then
               return;
            end if;
            Walk_Decls (D (AS_DECL_S, CL_N));
            VP := D (AS_VARIANT_PART, CL_N);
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
         if Include_Discs then
            Walk_Decls (D (SM_DISCRIMINANT_S, Base_Rec));
         end if;
         Walk_CL (CL);
      end For_Each_Record_Comp;

      procedure Append_Field (Comp_Id : TREE; FT : Type_Info) is
         FE     : Field_Entry;
         F_Pir  : constant String  := Elem_Storage_Pir_Type (Ctx, FT);
         F_Sz   : constant Natural := Elem_Storage_Size (Ctx, FT);
         F_Al   : constant Natural := Elem_Storage_Align (Ctx, FT);
         Off_Al : constant Natural := Align_Up (Offset, F_Al);
      begin
         if FIdx > 0 then
            Append (Fields_S, ", ");
         end if;
         Append (Fields_S, F_Pir);
         Offset := Off_Al + F_Sz;
         if F_Al > Max_Al then
            Max_Al := F_Al;
         end if;
         FE.Field_Idx   := FIdx;
         FE.In_Union    := False;
         FE.Byte_Offset := Off_Al;
         FE.Field_Size  := F_Sz;
         Field_Maps.Include (Ctx.Fields, Tree_Key (Comp_Id), FE);
         declare
            Can_K : constant Unsigned_32 := Tree_Key (Canonical_Def (Comp_Id));
         begin
            if Can_K /= Tree_Key (Comp_Id) then
               Field_Maps.Include (Ctx.Fields, Can_K, FE);
            end if;
         end;
         FIdx := FIdx + 1;
      end Append_Field;

      procedure Append_Comp_Field (CID : TREE) is
         CT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
      begin
         Append_Field (CID, Get_Type_Info (Ctx, CT));
      end Append_Comp_Field;

      procedure Append_Decl_Fields is new For_Each_Decl_Comp (Append_Comp_Field);

      procedure Walk_Comp_List_Fixed (CL : TREE) is
         VP : TREE;

         procedure Build_Variant_Part
           (VP         : TREE;
            Union_Sym  : String;
            Union_Pos  : Natural;
            Out_Max_Sz : out Natural;
            Out_Max_Al : out Natural;
            Out_Keys   : out U32_Vecs.Vector)
         is
            VS       : constant TREE := D (AS_VARIANT_S, VP);
            VList    : SEQ_TYPE := MAKE;
            VNode    : TREE;
            U_Fields : Unbounded_String;
            U_Max_Sz : Natural := 1;
            U_Max_Al : Natural := 1;
            VCount   : Natural := 0;
            Res_Keys : U32_Vecs.Vector;
         begin
            if not Is_Void_Tree (VS) then
               VList := LIST (VS);
            end if;
            while not IS_EMPTY (VList) loop
               POP (VList, VNode);
               if KIND (VNode) = DN_VARIANT then
                  declare
                     VCL    : constant TREE := D (AS_COMP_LIST, VNode);
                     VSym   : constant String := Union_Sym & "_v" & Img (VCount);
                     VF_Str : Unbounded_String;
                     VF_Idx : Natural := 0;
                     V_Off  : Natural := 0;
                     V_Al   : Natural := 1;

                     procedure Append_Var_Field (VCID : TREE) is
                        CT      : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, VCID));
                        FT      : constant Type_Info := Get_Type_Info (Ctx, CT);
                        F_Pir   : constant String  := Elem_Storage_Pir_Type (Ctx, FT);
                        F_Sz    : constant Natural := Elem_Storage_Size (Ctx, FT);
                        F_Al    : constant Natural := Elem_Storage_Align (Ctx, FT);
                        V_Off_A : constant Natural := Align_Up (V_Off, F_Al);
                        FE      : Field_Entry;
                        VCK     : constant Unsigned_32 := Tree_Key (VCID);
                     begin
                        if VF_Idx > 0 then
                           Append (VF_Str, ", ");
                        end if;
                        Append (VF_Str, F_Pir);
                        V_Off := V_Off_A + F_Sz;
                        if F_Al > V_Al then V_Al := F_Al; end if;
                        FE.Field_Idx   := Union_Pos;
                        FE.In_Union    := True;
                        FE.Byte_Offset := V_Off_A;
                        FE.Field_Size  := F_Sz;
                        Field_Maps.Include (Ctx.Fields, VCK, FE);
                        U32_Vecs.Append (Res_Keys, VCK);
                        VF_Idx := VF_Idx + 1;
                     end Append_Var_Field;

                     procedure Walk_Var_Fields is new For_Each_Decl_Comp (Append_Var_Field);
                  begin
                     if not Is_Void_Tree (VCL) then
                        Walk_Var_Fields (D (AS_DECL_S, VCL));
                        declare
                           Sub_VP : constant TREE := D (AS_VARIANT_PART, VCL);
                        begin
                           if not Is_Void_Tree (Sub_VP) and then KIND (Sub_VP) = DN_VARIANT_PART then
                              declare
                                 Sub_USym : constant String := VSym & "_u" & Img (VF_Idx);
                                 Sub_Sz   : Natural := 0;
                                 Sub_Al   : Natural := 1;
                                 Sub_Keys : U32_Vecs.Vector;
                                 Sub_OffA : Natural;
                              begin
                                 Build_Variant_Part (Sub_VP, Sub_USym, Union_Pos, Sub_Sz, Sub_Al, Sub_Keys);
                                 if Sub_Sz > 0 then
                                    Sub_OffA := Align_Up (V_Off, Sub_Al);
                                    if VF_Idx > 0 then
                                       Append (VF_Str, ", ");
                                    end if;
                                    Append (VF_Str, Sub_USym);
                                    V_Off := Sub_OffA + Sub_Sz;
                                    if Sub_Al > V_Al then V_Al := Sub_Al; end if;
                                    VF_Idx := VF_Idx + 1;
                                    for SKI in 0 .. U32_Vecs.Last_Index (Sub_Keys) loop
                                       declare
                                          SK : constant Unsigned_32 := U32_Vecs.Element (Sub_Keys, Natural (SKI));
                                          FE : Field_Entry := Field_Maps.Element (Ctx.Fields, SK);
                                       begin
                                          FE.Byte_Offset := FE.Byte_Offset + Sub_OffA;
                                          Field_Maps.Include (Ctx.Fields, SK, FE);
                                          U32_Vecs.Append (Res_Keys, SK);
                                       end;
                                    end loop;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                     if VF_Idx = 0 then
                        VF_Str := To_Unbounded_String ("i8");
                        V_Off := 1;
                        V_Al  := 1;
                     else
                        V_Off := Align_Up (V_Off, V_Al);
                     end if;
                     Add_Type_Decl (Ctx.E, Format_Agg_Type (VSym, "struct", To_String (VF_Str)));
                     if VCount > 0 then
                        Append (U_Fields, ", ");
                     end if;
                     Append (U_Fields, VSym);
                     if V_Off > U_Max_Sz then U_Max_Sz := V_Off; end if;
                     if V_Al > U_Max_Al then U_Max_Al := V_Al; end if;
                     VCount := VCount + 1;
                  end;
               end if;
            end loop;
            Out_Keys := Res_Keys;
            if VCount > 0 then
               U_Max_Sz := Align_Up (U_Max_Sz, U_Max_Al);
               Add_Type_Decl (Ctx.E, Format_Agg_Type (Union_Sym, "union", To_String (U_Fields)));
               Out_Max_Sz := U_Max_Sz;
               Out_Max_Al := U_Max_Al;
            else
               Out_Max_Sz := 0;
               Out_Max_Al := 1;
            end if;
         end Build_Variant_Part;
      begin
         if Is_Void_Tree (CL) then
            return;
         end if;
         Append_Decl_Fields (D (AS_DECL_S, CL));
         -- Variant part -> PIR union of variant structs (supports arbitrary nesting)
         VP := D (AS_VARIANT_PART, CL);
         if not Is_Void_Tree (VP) and then KIND (VP) = DN_VARIANT_PART then
            declare
               Union_Sym : constant String := TName & "_u" & Img (FIdx);
               U_Max_Sz  : Natural := 0;
               U_Max_Al  : Natural := 1;
               U_Keys    : U32_Vecs.Vector;
               U_Off_A   : Natural;
            begin
               Build_Variant_Part (VP, Union_Sym, FIdx, U_Max_Sz, U_Max_Al, U_Keys);
               if U_Max_Sz > 0 then
                  U_Off_A := Align_Up (Offset, U_Max_Al);
                  for UKI in 0 .. U32_Vecs.Last_Index (U_Keys) loop
                     declare
                        UK : constant Unsigned_32 := U32_Vecs.Element (U_Keys, Natural (UKI));
                        FE : Field_Entry := Field_Maps.Element (Ctx.Fields, UK);
                     begin
                        FE.Byte_Offset := FE.Byte_Offset + U_Off_A;
                        Field_Maps.Include (Ctx.Fields, UK, FE);
                     end;
                  end loop;
                  if FIdx > 0 then
                     Append (Fields_S, ", ");
                  end if;
                  Append (Fields_S, Union_Sym);
                  Offset := U_Off_A + U_Max_Sz;
                  if U_Max_Al > Max_Al then Max_Al := U_Max_Al; end if;
                  FIdx := FIdx + 1;
               end if;
            end;
         end if;
      end Walk_Comp_List_Fixed;
   begin
      if Tree_Maps.Is_Empty (Ctx.Generic_Subst) and then Type_Maps.Contains (Ctx.Types, Key) then
         return Type_Maps.Element (Ctx.Types, Key);
      end if;
      -- Cycle guard for recursive access-to-record definitions (separate from Ctx.Types)
      if U32_Sets.Contains (Ctx.In_Progress_Recs, Key) then
         Info.Kind := TK_Record;
         Info.Pir_Type := To_Unbounded_String (TName);
         Info.Byte_Size := Target_Ptr_Bytes (Ctx);
         Info.Align := Target_Ptr_Align (Ctx);
         return Info;
      end if;
      Info.Kind := TK_Record;
      Info.Pir_Type := To_Unbounded_String (TName);
      Info.Byte_Size := 8;
      Info.Align := Target_Scalar_Align (Ctx, 8);

      if Is_Void_Tree (Base_Rec) or else KIND (Base_Rec) /= DN_RECORD then
         Add_Type_Decl (Ctx.E, Format_Agg_Type (TName, "struct", "i64"));
         Info.Byte_Size := 8;
         Info.Align := Target_Scalar_Align (Ctx, 8);
         if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
            Type_Maps.Include (Ctx.Types, Key, Info);
         end if;
         return Info;
      end if;

      U32_Sets.Include (Ctx.In_Progress_Recs, Key);

      -- Discriminants first
      Append_Decl_Fields (D (SM_DISCRIMINANT_S, Base_Rec));
      Walk_Comp_List_Fixed (D (SM_COMP_LIST, Base_Rec));

      -- LRM 13.4: apply record representation clause (`for R use record [at mod N;] ... end record;`)
      declare
         RR : constant TREE := D (SM_REPRESENTATION, Base_Rec);
      begin
         if not Is_Void_Tree (RR) and then KIND (RR) = DN_RECORD_REP then
            declare
               AC      : constant TREE := D (AS_ALIGNMENT_CLAUSE, RR);
               CRS     : constant TREE := D (AS_COMP_REP_S, RR);
               Rep_Al  : Natural := 1;
               Max_End : Natural := 0;
               Placed  : U32_Vecs.Vector;

               function Is_Placed (K : Unsigned_32) return Boolean is
               begin
                  for PI in 0 .. U32_Vecs.Last_Index (Placed) loop
                     if U32_Vecs.Element (Placed, Natural (PI)) = K then
                        return True;
                     end if;
                  end loop;
                  return False;
               end Is_Placed;

               procedure Place_Unmentioned (CID : TREE) is
                  CK : constant Unsigned_32 := Tree_Key (Canonical_Def (CID));
               begin
                  if Field_Maps.Contains (Ctx.Fields, CK) and then not Is_Placed (CK) then
                     declare
                        FE  : Field_Entry := Field_Maps.Element (Ctx.Fields, CK);
                        CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                        FT  : constant Type_Info := Get_Type_Info (Ctx, CT);
                        Al  : constant Natural := Elem_Storage_Align (Ctx, FT);
                        Off : constant Natural := Align_Up (Max_End, Al);
                     begin
                        FE.Has_Explicit_Offset := True;
                        FE.Byte_Offset := Off;
                        FE.Bit_Offset  := 0;
                        FE.Bit_Size    := 0;
                        Field_Maps.Include (Ctx.Fields, CK, FE);
                        if Tree_Key (CID) /= CK then
                           Field_Maps.Include (Ctx.Fields, Tree_Key (CID), FE);
                        end if;
                        U32_Vecs.Append (Placed, CK);
                        Max_End := Off + Max_Nat (1, FE.Field_Size);
                        if Al > Rep_Al then Rep_Al := Al; end if;
                     end;
                  end if;
               end Place_Unmentioned;

               procedure Place_All_Unmentioned is new For_Each_Record_Comp (Place_Unmentioned);
            begin
               if not Is_Void_Tree (AC) and then not Is_Void_Tree (D (AS_EXP, AC)) then
                  declare
                     AV : constant TREE := Safe_SM_Value (D (AS_EXP, AC));
                  begin
                     if Has_Static_Val (AV) then
                        declare
                           AI : constant Integer_64 := Eval_Int64 (AV);
                        begin
                           if AI >= 1 and then AI <= 64 then
                              Rep_Al := Natural (AI);
                           end if;
                        end;
                     end if;
                  end;
               end if;
               if not Is_Void_Tree (CRS) then
                  declare
                     CRL : SEQ_TYPE := LIST (CRS);
                     CR  : TREE;
                  begin
                     while not IS_EMPTY (CRL) loop
                        POP (CRL, CR);
                        if KIND (CR) = DN_COMP_REP then
                           declare
                              CID   : constant TREE := Canonical_Def (Get_Name_Defn (D (AS_NAME, CR)));
                              CK    : constant Unsigned_32 := Tree_Key (CID);
                              Pos_E : constant TREE := D (AS_EXP, CR);
                              Rng   : constant TREE := D (AS_RANGE, CR);
                              Pos_B : Integer_64 := 0;
                              Lo_B  : Integer_64 := 0;
                              Hi_B  : Integer_64 := 7;
                           begin
                              if not Is_Void_Tree (Pos_E) and then Has_Static_Val (Safe_SM_Value (Pos_E)) then
                                 Pos_B := Eval_Int64 (Safe_SM_Value (Pos_E));
                              end if;
                              if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                                 declare
                                    RLo, RHi : Integer_64;
                                    RValid   : Boolean;
                                 begin
                                    Get_Range_Bounds (Rng, Lo => RLo, Hi => RHi, Valid => RValid);
                                    if RValid then
                                       Lo_B := RLo;
                                       Hi_B := RHi;
                                    end if;
                                 end;
                              end if;
                              if Pos_B >= 0 and then Lo_B >= 0 and then Hi_B >= Lo_B and then Field_Maps.Contains (Ctx.Fields, CK) then
                                 declare
                                    Start_Bit : constant Integer_64 := Pos_B * 8 + Lo_B;
                                    End_Bit   : constant Integer_64 := Pos_B * 8 + Hi_B;
                                    End_Byte  : constant Natural := Natural (End_Bit / 8) + 1;
                                    FE        : Field_Entry := Field_Maps.Element (Ctx.Fields, CK);
                                 begin
                                    FE.Has_Explicit_Offset := True;
                                    FE.Byte_Offset := Natural (Start_Bit / 8);
                                    FE.Bit_Offset  := Natural (Start_Bit mod 8);
                                    -- P3-6.3: Only treat scalar fields as scalar bitfields; composite fields at byte boundary use byte offset
                                    declare
                                       CT_R     : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, CID));
                                       FT_R     : constant Type_Info := Get_Type_Info (Ctx, CT_R);
                                       Comp_End : Natural := End_Byte;

                                       procedure Sync_Disc_Field (ID_S : TREE) is
                                       begin
                                          if Tree_Key (Canonical_Def (ID_S)) = CK and then Tree_Key (ID_S) /= CK then
                                             Field_Maps.Include (Ctx.Fields, Tree_Key (ID_S), FE);
                                          end if;
                                       end Sync_Disc_Field;
                                       procedure Sync_Discs is new For_Each_Decl_Comp (Sync_Disc_Field);
                                    begin
                                       if FT_R.Kind = TK_Scalar then
                                          FE.Bit_Size := Natural (End_Bit - Start_Bit + 1);
                                       else
                                          FE.Bit_Size := 0;
                                          declare
                                             Comp_Sz : constant Natural := Elem_Storage_Size (Ctx, FT_R);
                                          begin
                                             if FE.Byte_Offset + Comp_Sz > Comp_End then
                                                Comp_End := FE.Byte_Offset + Comp_Sz;
                                             end if;
                                          end;
                                       end if;
                                       Field_Maps.Include (Ctx.Fields, CK, FE);
                                       -- Sync raw full-view discriminant ID if private/incomplete record differs from Canonical_Def
                                       Sync_Discs (D (SM_DISCRIMINANT_S, Base_Rec));
                                       U32_Vecs.Append (Placed, CK);
                                       if Comp_End > Max_End then
                                          Max_End := Comp_End;
                                       end if;
                                    end;
                                 end;
                              end if;
                           end;
                        end if;
                     end loop;
                  end;
               end if;
               -- Place any unmentioned components after explicitly placed ones
               Place_All_Unmentioned (D (SM_COMP_LIST, Base_Rec), Include_Discs => True);
               if Max_End = 0 then
                  Max_End := 1;
               end if;
               -- P3-6.5: Honor explicit `for R'Size use N;` if larger than placed fields
               Max_End := Max_Nat (Max_End, Min_Bytes_From_SM_Size (Base_Rec));
               -- Round Rep_Al up to a valid power-of-two alignment for PIR `.type @T, struct, align N`
               declare
                  P2_Al : Natural := 1;
               begin
                  while P2_Al < Rep_Al and then P2_Al < 64 loop
                     P2_Al := P2_Al * 2;
                  end loop;
                  Rep_Al := P2_Al;
               end;
               Offset := Align_Up (Max_End, Rep_Al);
               Max_Al := Rep_Al;
               -- H12: Emit PIR v1.0.0 explicit-offset `.type @T, layout, size S, align A`
               -- so C ABI lowering (ARM64 HFA, SysV x64 SSE/INT) classifies rep'd records accurately!
               declare
                  LF_Buf : Unbounded_String;

                  procedure Append_LF (CID : TREE) is
                     Can_C : constant TREE := Canonical_Def (CID);
                     CK    : constant Unsigned_32 := Tree_Key (Can_C);
                  begin
                     if not Field_Maps.Contains (Ctx.Fields, CK) then
                        return;
                     end if;
                     declare
                        FE  : constant Field_Entry := Field_Maps.Element (Ctx.Fields, CK);
                        CT  : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, Can_C));
                        FT  : constant Type_Info := Get_Type_Info (Ctx, CT);
                        FSz : constant Natural := Elem_Storage_Size (Ctx, FT);
                        FPT : constant String := Elem_Storage_Pir_Type (Ctx, FT, Exact_Dims => True);
                     begin
                        if FE.Has_Explicit_Offset
                          and then FE.Bit_Offset = 0
                          and then (FT.Kind /= TK_Scalar or else FE.Bit_Size = FT.Byte_Size * 8)
                          and then FSz > 0
                          and then FE.Byte_Offset + FSz <= Offset
                        then
                           Append (LF_Buf, "    .at " & Img (FE.Byte_Offset) & ", " & FPT & ASCII.LF);
                        end if;
                     end;
                  end Append_LF;

                  procedure Append_All_LF is new For_Each_Record_Comp (Append_LF);
               begin
                  Append_All_LF (D (SM_COMP_LIST, Base_Rec), Include_Discs => True);
                  if Length (LF_Buf) > 0 then
                     Add_Type_Decl (Ctx.E,
                       ".type " & TName & ", layout, size " & Img (Offset) & ", align " & Img (Max_Al) &
                       ASCII.LF & To_String (LF_Buf) & ".endtype");
                  else
                     Add_Type_Decl (Ctx.E,
                       Format_Agg_Type (TName, "struct", "array(" & Img (Offset) & ", i8)", Align => Max_Al));
                  end if;
               end;
               Info.Byte_Size := Offset;
               Info.Align := Max_Al;
               U32_Sets.Exclude (Ctx.In_Progress_Recs, Key);
               if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
                  Type_Maps.Include (Ctx.Types, Key, Info);
               end if;
               return Info;
            end;
         end if;
      end;

      if FIdx = 0 then
         -- Empty record (e.g. null;) -> single i8 dummy byte
         Fields_S := To_Unbounded_String ("i8");
         Offset := 1;
         Max_Al := 1;
      else
         Offset := Align_Up (Offset, Max_Al);
      end if;

      -- Honor explicit `for R'Size use N;` on non-rep-clause records if larger than natural size
      declare
         Min_B : constant Natural := Align_Up (Min_Bytes_From_SM_Size (Base_Rec), Max_Al);
      begin
         if Min_B > Offset then
            Append (Fields_S, ", array(" & Img (Min_B - Offset) & ", i8)");
            Offset := Min_B;
         end if;
      end;

      Add_Type_Decl (Ctx.E, Format_Agg_Type (TName, "struct", To_String (Fields_S)));
      Info.Byte_Size := Offset;
      Info.Align := Max_Al;
      U32_Sets.Exclude (Ctx.In_Progress_Recs, Key);
      if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
         Type_Maps.Include (Ctx.Types, Key, Info);
      end if;
      return Info;
   end Build_Record_Type;

   function Is_Bit_Packed_Bool_Array (Ctx : Context; TS : TREE) return Boolean is
      R : constant TREE := Subst_Resolve_Type (Ctx, TS);
      BT : TREE;
      Comp_T : TREE;
      Is_P : Boolean := False;
   begin
      if Is_Void_Tree (R) or else (KIND (R) /= DN_ARRAY and then KIND (R) /= DN_CONSTRAINED_ARRAY) then
         return False;
      end if;
      BT := Subst_Base_Type (Ctx, R);
      if Is_Void_Tree (BT) or else KIND (BT) /= DN_ARRAY then
         return False;
      end if;
      Comp_T := Subst_Resolve_Type (Ctx, D (SM_COMP_TYPE, BT));
      if Is_Void_Tree (Comp_T) or else not Is_Boolean_Type (Comp_T) then
         return False;
      end if;
      -- Reject component types with non-identity enumeration representation clauses (0/1 required for 1-bit packing)
      if Query_Enum_Rep (Subst_Base_Type (Ctx, Comp_T)).Non_Ident then
         return False;
      end if;
      -- Check SM_IS_PACKED on this array base type or any ancestor derived array type
      declare
         Cur : TREE := BT;
      begin
         for Step in 1 .. 16 loop
            exit when Is_Void_Tree (Cur);
            if KIND (Cur) = DN_ARRAY and then DB (SM_IS_PACKED, Cur) then
               Is_P := True;
               exit;
            end if;
            if (KIND (Cur) = DN_ARRAY or else KIND (Cur) = DN_CONSTRAINED_ARRAY)
              and then not Is_Void_Tree (D (SM_DERIVED, Cur))
            then
               Cur := Subst_Base_Type (Ctx, D (SM_DERIVED, Cur));
            else
               exit;
            end if;
         end loop;
      end;
      return Is_P;
   end Is_Bit_Packed_Bool_Array;

   function Get_Type_Info (Ctx : Context; Raw_Type : TREE) return Type_Info is
      R   : constant TREE := Subst_Resolve_Type (Ctx, Raw_Type);
      Key : constant Unsigned_32 := Tree_Key (R);
      Info : Type_Info;
   begin
      if Is_Void_Tree (R) then
         Info.Kind := TK_Void;
         Info.Pir_Type := To_Unbounded_String ("void");
         return Info;
      end if;

      if Tree_Maps.Is_Empty (Ctx.Generic_Subst) and then Type_Maps.Contains (Ctx.Types, Key) then
         return Type_Maps.Element (Ctx.Types, Key);
      end if;

      if Is_Task_Type (R) then
         Info.Kind      := TK_Scalar;
         Info.Pir_Type  := To_Unbounded_String ("ptr");
         Info.Byte_Size := Target_Ptr_Bytes (Ctx);
         Info.Align     := Target_Ptr_Align (Ctx);
         if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then Type_Maps.Include (Ctx.Types, Key, Info); end if;
         return Info;

      elsif Is_Scalar_Type (R) then
         declare
            Eff_R : TREE := R;
            Bits  : Natural;
         begin
            -- If R is a scalar subtype inside a generic whose SM_BASE_TYPE resolves to a
            -- different instantiated base type (e.g. subtype Small is T range 1..10, or
            -- subtype Low_F is T digits 5), always inherit the instantiated base's PIR width
            -- unless R itself has an explicit CD_IMPL_SIZE > 0 (prevents in-out width mismatch!).
            if not Tree_Maps.Is_Empty (Ctx.Generic_Subst)
              and then (KIND (R) = DN_INTEGER or else KIND (R) = DN_FLOAT or else KIND (R) = DN_FIXED or else KIND (R) = DN_ENUMERATION)
            then
               declare
                  SB : constant TREE := Subst_Base_Type (Ctx, R);
               begin
                  if not Is_Void_Tree (SB) and then SB /= R
                    and then (not Has_Static_Val (D (CD_IMPL_SIZE, R)) or else Eval_Int64 (D (CD_IMPL_SIZE, R)) <= 0)
                  then
                     Eff_R := SB;
                  end if;
               end;
            end if;
            Info.Kind      := TK_Scalar;
            Info.Pir_Type  := To_Unbounded_String (Pir_Scalar_Type (Eff_R));
            if To_String (Info.Pir_Type) = "ptr" then
               Info.Byte_Size := Target_Ptr_Bytes (Ctx);
               Info.Align     := Target_Ptr_Align (Ctx);
            else
               Bits           := Scalar_Bits (Eff_R);
               Info.Byte_Size := Max_Nat (1, Bits / 8);
               Info.Align     := Target_Scalar_Align (Ctx, Info.Byte_Size);
            end if;
         end;
         if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then Type_Maps.Include (Ctx.Types, Key, Info); end if;
         return Info;

      elsif Is_Record_Type (R) or else (KIND (R) = DN_CONSTRAINED_RECORD and then Is_Record_Type (Subst_Base_Type (Ctx, R))) then
         Info := Build_Record_Type (Ctx, R);
         if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
            Type_Maps.Include (Ctx.Types, Key, Info);
         end if;
         return Info;

      elsif Is_Constrained_Array (R) then
         declare
            Base   : constant TREE := Subst_Base_Type (Ctx, R);
            Elem_T : constant TREE := Subst_Tree (Ctx, D (SM_COMP_TYPE, Base));
            EI     : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
            Sub_S  : constant TREE := D (SM_INDEX_SUBTYPE_S, R);
            List_S : SEQ_TYPE := LIST (Sub_S);
            Idx_T  : TREE;
            Dim    : Natural := 0;
            Total  : Integer_64 := 1;
            All_St : Boolean := True;
         begin
            Info.Kind := TK_Constrained_Array;
            Info.Elem_Type := Elem_T;
            while not IS_EMPTY (List_S) and then Dim < Max_Array_Dims loop
               POP (List_S, Idx_T);
               Idx_T := Subst_Resolve_Type (Ctx, Idx_T);
               Dim := Dim + 1;
               declare
                  St : Boolean;
                  Lo, Hi : Integer_64;
               begin
                  Get_Discrete_Bounds_Ctx (Ctx, Idx_T, St, Lo, Hi, Ignore_Discs => True);
                  Info.Dims (Dim) := (Is_Static => St, First => Lo, Last => Hi, Idx_Type => Idx_T);
                  if not St and then not Is_Void_Tree (Idx_T) and then not Saved_Range_Maps.Contains (Ctx.Saved_Type_Ranges, Tree_Key (Idx_T)) then
                     -- Register deterministic cross-CU symbol for external library named constrained array subtypes
                     declare
                        Arr_SN : constant TREE := D (XD_SOURCE_NAME, R);
                        IT_SN  : constant TREE := D (XD_SOURCE_NAME, Idx_T);
                        IT_Is_Named : constant Boolean :=
                          not Is_Void_Tree (IT_SN) and then KIND (IT_SN) in CLASS_TYPE_NAME
                          and then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, IT_SN)) = Idx_T;
                     begin
                        if not IT_Is_Named and then not Is_Void_Tree (Arr_SN)
                          and then KIND (Arr_SN) in CLASS_TYPE_NAME
                          and then Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Arr_SN)) = R
                          and then Is_Library_Level (Arr_SN)
                        then
                           U32_Str_Maps.Include (Ctx.Ext_Type_Range_Syms, Tree_Key (Idx_T),
                              To_Unbounded_String ("@ada_sr__" & Qualified_Ada_Name (Arr_SN) & "__d" & Img (Dim)));
                        end if;
                     end;
                  end if;
                  if St then
                     if Hi >= Lo then
                        if Hi = Integer_64'Last and then Lo = Integer_64'First then
                           All_St := False;
                        else
                           declare
                              U_Hi : constant Unsigned_64 := U64_Mod (Hi);
                              U_Lo : constant Unsigned_64 := U64_Mod (Lo);
                              Span : constant Unsigned_64 := (U_Hi - U_Lo) + U64_One;
                           begin
                              if Span > To_U64 (16_777_216) or else To_U64 (Total) * Span > To_U64 (16_777_216) then
                                 All_St := False;
                              else
                                 Total := Total * To_I64 (Span);
                              end if;
                           end;
                        end if;
                     else
                        Total := 0;
                     end if;
                  else
                     All_St := False;
                  end if;
               end;
            end loop;
            Info.NDims := Dim;
            Info.Is_Bit_Packed := Is_Bit_Packed_Bool_Array (Ctx, R);
            declare
               E_Pir : constant String := Elem_Storage_Pir_Type (Ctx, EI);
               E_Al  : Natural;
            begin
               if Info.Is_Bit_Packed then
                  E_Al := 1;
               else
                  E_Al := Elem_Storage_Align (Ctx, EI);
               end if;
               Info.Align := E_Al;
               if All_St and then Total <= 16_777_216 then
                  Info.Is_Dynamic := False;
                  declare
                     N_Elems : constant Long_Integer :=
                       Max_I64 (1, Long_Integer (Total));
                     Elem_Stride : constant Long_Integer :=
                       Long_Integer (Elem_Storage_Size (Ctx, EI));
                     Tot_Bytes : Long_Integer;
                     TName   : constant String :=
                       "@ada_arr_" & Tree_Key_Str (R) &
                       A83_Strings.Sel_Str (not Tree_Maps.Is_Empty (Ctx.Generic_Subst), To_String (Ctx.Gen_Inst_Tag), "");
                  begin
                     declare
                        Min_B : constant Long_Integer :=
                          Long_Integer (Align_Up (Min_Bytes_From_SM_Size (Subst_Base_Type (Ctx, R)), E_Al));
                     begin
                        if Info.Is_Bit_Packed then
                           Tot_Bytes := Max_I64 (1, (Long_Integer (Total) + 7) / 8);
                        else
                           Tot_Bytes := N_Elems * Elem_Stride;
                        end if;
                        if Min_B > Tot_Bytes and then Min_B <= 67_108_864 then
                           if Info.Is_Bit_Packed then
                              Tot_Bytes := Min_B;
                           else
                              Add_Type_Decl (Ctx.E,
                                Format_Agg_Type (TName, "struct",
                                  "array(" & Img (N_Elems) & ", " & E_Pir & "), array(" & Img (Min_B - Tot_Bytes) & ", i8)"));
                              Tot_Bytes := Min_B;
                              Info.Pir_Type := To_Unbounded_String (TName);
                              Info.Byte_Size := Natural (Tot_Bytes);
                              if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
                                 Type_Maps.Include (Ctx.Types, Key, Info);
                              end if;
                              return Info;
                           end if;
                        end if;
                     end;
                     if Tot_Bytes <= 67_108_864 then
                        if Info.Is_Bit_Packed then
                           Add_Type_Decl (Ctx.E,
                             ".type " & TName & ", array, " & Img (Tot_Bytes) & ", i8");
                        else
                           Add_Type_Decl (Ctx.E,
                             ".type " & TName & ", array, " & Img (N_Elems) & ", " & E_Pir);
                        end if;
                        Info.Pir_Type := To_Unbounded_String (TName);
                        Info.Byte_Size := Natural (Tot_Bytes);
                     else
                        Info.Is_Dynamic := True;
                        Info.Pir_Type := To_Unbounded_String ("ptr");
                        Info.Byte_Size := Target_Ptr_Bytes (Ctx);
                        Info.Align := Target_Ptr_Align (Ctx);
                     end if;
                  end;
               else
                  Info.Is_Dynamic := True;
                  Info.Pir_Type := To_Unbounded_String ("ptr");
                  Info.Byte_Size := Target_Ptr_Bytes (Ctx);
                  Info.Align := Target_Ptr_Align (Ctx);
               end if;
            end;
            if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
               Type_Maps.Include (Ctx.Types, Key, Info);
            end if;
            return Info;
         end;

      elsif Is_Unconstrained_Array (R) then
         declare
            Elem_T : constant TREE := Subst_Tree (Ctx, D (SM_COMP_TYPE, R));
            Idx_S  : constant TREE := D (SM_INDEX_S, R);
            IL     : SEQ_TYPE := LIST (Idx_S);
            Idx_N  : TREE;
            Dim    : Natural := 0;
         begin
            Info.Kind := TK_Unconstrained_Array;
            Info.Elem_Type := Elem_T;
            Info.Is_Bit_Packed := Is_Bit_Packed_Bool_Array (Ctx, R);
            while not IS_EMPTY (IL) and then Dim < Max_Array_Dims loop
               POP (IL, Idx_N);
               Dim := Dim + 1;
               Info.Dims (Dim).Idx_Type := Subst_Resolve_Type (Ctx, D (SM_TYPE_SPEC, Idx_N));
            end loop;
            Info.NDims := Dim;
            Info.Pir_Type := To_Unbounded_String ("ptr");
            Info.Byte_Size := Target_Ptr_Bytes (Ctx);
            Info.Align := Target_Ptr_Align (Ctx);
            if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
               Type_Maps.Include (Ctx.Types, Key, Info);
            end if;
            return Info;
         end;

      else
         Info.Kind := TK_Scalar;
         Info.Pir_Type := To_Unbounded_String ("i64");
         Info.Byte_Size := 8;
         Info.Align := Target_Scalar_Align (Ctx, 8);
         if Tree_Maps.Is_Empty (Ctx.Generic_Subst) then
            Type_Maps.Include (Ctx.Types, Key, Info);
         end if;
         return Info;
      end if;
   end Get_Type_Info;

   function Is_C_Interfaced (Subp_Id : TREE) return Boolean is
      Can   : constant TREE := Canonical_Def (Subp_Id);
      Iface : TREE;
   begin
      if Is_Void_Tree (Can) or else KIND (Can) not in CLASS_SUBPROG_NAME then
         return False;
      end if;
      Iface := D (SM_INTERFACE, Can);
      if Is_Void_Tree (Iface) then
         return False;
      end if;
      if KIND (Iface) = DN_TXTREP then
         return True;
      end if;
      declare
         SN : constant String := Sym_Name (Iface);
      begin
         return SN = "C" or else (SN'Length >= 2 and then SN (SN'First) = '"');
      end;
   end Is_C_Interfaced;

   function C_Import_Name (Subp_Id : TREE) return String is
      Can   : constant TREE := Canonical_Def (Subp_Id);
      Iface : TREE;
   begin
      if not Is_Void_Tree (Can) and then KIND (Can) in CLASS_SUBPROG_NAME then
         Iface := D (SM_INTERFACE, Can);
         if not Is_Void_Tree (Iface) then
            declare
               SN : constant String := Sym_Name (Iface);
            begin
               if KIND (Iface) = DN_TXTREP or else (SN'Length >= 2 and then SN (SN'First) = '"') then
                  declare
                     Raw : constant String := Decode_Ada_String_Lit (SN);
                  begin
                     if Raw'Length > 0 then
                        return Raw;
                     end if;
                  end;
               end if;
            end;
         end if;
      end if;
      return Sanitize_Ident (Sym_Name (Can));
   end C_Import_Name;

   procedure Scan_C_Export_Pragmas (Ctx : Context; Decl_List : TREE) is
      L  : SEQ_TYPE;
      It : TREE;
   begin
      if Is_Void_Tree (Decl_List) then
         return;
      end if;
      L := LIST (Decl_List);
      while not IS_EMPTY (L) loop
         POP (L, It);
         if KIND (It) = DN_PRAGMA then
            declare
               PN : constant TREE := D (AS_USED_NAME_ID, It);
               GS : constant TREE := D (AS_GENERAL_ASSOC_S, It);
            begin
               if not Is_Void_Tree (PN) and then Sym_Name (PN) = "EXPORT"
                 and then not Is_Void_Tree (GS) and then not IS_EMPTY (LIST (GS))
               then
                  declare
                     AL   : SEQ_TYPE := LIST (GS);
                     A1, A2, A3 : TREE := CONST_VOID;
                     Lang : Unbounded_String;
                     Ext  : Unbounded_String;
                     Defs : TREE := CONST_VOID;
                     procedure Register_Id (ID : TREE) is
                        Can_Id : constant TREE := Canonical_Def (ID);
                     begin
                        if not Is_Void_Tree (Can_Id) and then KIND (Can_Id) in CLASS_SUBPROG_NAME then
                           if Length (Ext) > 0 then
                              U32_Str_Maps.Include (Ctx.C_Export_Names, Tree_Key (Can_Id), Ext);
                           else
                              U32_Str_Maps.Include (Ctx.C_Export_Names, Tree_Key (Can_Id), To_Unbounded_String (Sanitize_Ident (Sym_Name (Can_Id))));
                           end if;
                        end if;
                     end Register_Id;
                  begin
                     if not IS_EMPTY (AL) then POP (AL, A1); end if;
                     if not IS_EMPTY (AL) then POP (AL, A2); end if;
                     if not IS_EMPTY (AL) then POP (AL, A3); end if;
                     if not Is_Void_Tree (A1) and then KIND (A1) = DN_ASSOC then
                        A1 := D (AS_EXP, A1);
                     end if;
                     if not Is_Void_Tree (A1) then
                        Lang := To_Unbounded_String (Sym_Name (A1));
                     end if;
                     if To_String (Lang) = "C" and then not Is_Void_Tree (A2) then
                        if KIND (A2) = DN_ASSOC then
                           A2 := D (AS_EXP, A2);
                        end if;
                        if not Is_Void_Tree (A3) then
                           if KIND (A3) = DN_ASSOC then
                              A3 := D (AS_EXP, A3);
                           end if;
                           if KIND (A3) = DN_STRING_LITERAL then
                              Ext := To_Unbounded_String (Decode_Ada_String_Lit (Sym_Name (A3)));
                           end if;
                        end if;
                        Defs := Get_Name_Defn (A2);
                        if not Is_Void_Tree (Defs) then
                           if KIND (Defs) = DN_LIST then
                              declare
                                 DL : SEQ_TYPE := LIST (Defs);
                                 ID : TREE;
                              begin
                                 while not IS_EMPTY (DL) loop
                                    POP (DL, ID);
                                    Register_Id (ID);
                                 end loop;
                              end;
                           else
                              Register_Id (Defs);
                           end if;
                        end if;
                     end if;
                  end;
               end if;
            end;
         end if;
      end loop;
   end Scan_C_Export_Pragmas;

   function Get_C_Export_Name (Ctx : Context; Subp_Id : TREE) return String is
      Can : constant TREE := Canonical_Def (Subp_Id);
      Key : Unsigned_32;
   begin
      if Is_Void_Tree (Can) or else KIND (Can) not in CLASS_SUBPROG_NAME then
         return "";
      end if;
      Key := Tree_Key (Can);
      if U32_Str_Maps.Contains (Ctx.C_Export_Names, Key) then
         return To_String (U32_Str_Maps.Element (Ctx.C_Export_Names, Key));
      end if;
      declare
         Reg : constant TREE := D (XD_REGION, Can);
      begin
         if not Is_Void_Tree (Reg) and then KIND (Reg) = DN_PACKAGE_ID then
            declare
               RK : constant Unsigned_32 := Tree_Key (Canonical_Def (Reg));
               PS : constant TREE := D (SM_SPEC, Canonical_Def (Reg));
            begin
               if not U32_Sets.Contains (Ctx.C_Export_Scanned, RK) then
                  U32_Sets.Include (Ctx.C_Export_Scanned, RK);
                  if not Is_Void_Tree (PS) and then KIND (PS) = DN_PACKAGE_SPEC then
                     Scan_C_Export_Pragmas (Ctx, D (AS_DECL_S1, PS));
                     Scan_C_Export_Pragmas (Ctx, D (AS_DECL_S2, PS));
                  end if;
               end if;
            end;
         end if;
      end;
      if U32_Str_Maps.Contains (Ctx.C_Export_Names, Key) then
         return To_String (U32_Str_Maps.Element (Ctx.C_Export_Names, Key));
      end if;
      return "";
   end Get_C_Export_Name;

   function C_Param_Ext_Attr (Ctx : Context; Param_Type : TREE) return String is
      PTI : constant Type_Info := Get_Type_Info (Ctx, Param_Type);
      PT  : constant String := To_String (PTI.Pir_Type);
   begin
      if PTI.Kind = TK_Scalar and then (PT = "i8" or else PT = "i16" or else PT = "i32") then
         if Is_Unsigned_Scalar (Param_Type, PT) then
            return " zeroext";
         else
            return " signext";
         end if;
      end if;
      return "";
   end C_Param_Ext_Attr;

   function C_Ret_Ext_Attr (Ctx : Context; Ret_Type : TREE) return String is
      RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_Type);
      PT  : constant String := To_String (RTI.Pir_Type);
   begin
      if RTI.Kind = TK_Scalar and then (PT = "i8" or else PT = "i16" or else PT = "i32") then
         if Is_Unsigned_Scalar (Ret_Type, PT) then
            return ", zeroext";
         else
            return ", signext";
         end if;
      end if;
      return "";
   end C_Ret_Ext_Attr;

   function Ensure_Dbg_Base
     (Ctx  : Context;
      Id   : String;
      Name : String;
      Bits : Natural;
      Enc  : String) return String
   is
   begin
      Pir_Emit.Add_Dbg_Decl
        (Ctx.E, Id,
         ".dbg_base " & Id & ", name=""" & Escape_Pir_String (Name) &
         """, bits=" & Img (Bits) & ", enc=" & Enc);
      return Id;
   end Ensure_Dbg_Base;

   function Get_Dbg_Type_Id (Ctx : Context; Ada_Type : TREE) return String is
      R : constant TREE := Subst_Resolve_Type (Ctx, Ada_Type);
   begin
      if Is_Void_Tree (R) then
         return Ensure_Dbg_Base (Ctx, "!t_ptr", "Address", 64, "address");
      end if;
      declare
         TI : constant Type_Info := Get_Type_Info (Ctx, R);
         PT : constant String := To_String (TI.Pir_Type);
      begin
         if TI.Kind /= TK_Scalar or else PT = "ptr" then
            return Ensure_Dbg_Base (Ctx, "!t_ptr", "Address", 64, "address");
         elsif Is_Boolean_Type (R) then
            return Ensure_Dbg_Base (Ctx, "!t_bool", "Boolean", 8, "bool");
         elsif Is_Character_Type (R) then
            return Ensure_Dbg_Base (Ctx, "!t_char", "Character", 8, "char");
         elsif PT = "f32" then
            return Ensure_Dbg_Base (Ctx, "!t_f32", "Float", 32, "float");
         elsif PT = "f64" then
            return Ensure_Dbg_Base (Ctx, "!t_f64", "Long_Float", 64, "float");
         else
            declare
               Uns  : constant Boolean := Is_Unsigned_Scalar (R, PT);
               Bits : Natural := 32;
               BId  : Unbounded_String;
            begin
               if PT = "i8" then
                  Bits := 8;
               elsif PT = "i16" then
                  Bits := 16;
               elsif PT = "i64" then
                  Bits := 64;
               end if;
               if Uns then
                  BId := To_Unbounded_String
                    (Ensure_Dbg_Base (Ctx, "!t_u" & Img (Bits), "u" & Img (Bits), Bits, "unsigned"));
               else
                  BId := To_Unbounded_String
                    (Ensure_Dbg_Base (Ctx, "!t_i" & Img (Bits), "i" & Img (Bits), Bits, "signed"));
               end if;
               if Is_Discrete_Type (R) and then (KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION) then
                  declare
                     St     : Boolean := False;
                     Lo, Hi : Integer_64 := 0;
                  begin
                     Get_Discrete_Bounds (R, St, Lo, Hi);
                     if St and then Lo <= Hi and then not Is_Void_Tree (D (SM_RANGE, R)) then
                        declare
                           SR_Id : constant String := "!t_sr_" & Tree_Key_Str (R);
                           SN    : TREE := CONST_VOID;
                           TName : Unbounded_String := To_Unbounded_String ("subtype_" & Tree_Key_Str (R));
                        begin
                           if KIND (R) in CLASS_NON_TASK then
                              SN := D (XD_SOURCE_NAME, R);
                              if not Is_Void_Tree (SN) and then Sym_Name (SN)'Length > 0 then
                                 TName := To_Unbounded_String (Sym_Name (SN));
                              end if;
                           end if;
                           Pir_Emit.Add_Dbg_Decl
                             (Ctx.E, SR_Id,
                              ".dbg_subrange " & SR_Id & ", name=""" & Escape_Pir_String (To_String (TName)) &
                              """, base=" & To_String (BId) &
                              ", lo=" & Img (Long_Integer (Lo)) &
                              ", hi=" & Img (Long_Integer (Hi)));
                           return SR_Id;
                        end;
                     end if;
                  end;
               end if;
               return To_String (BId);
            end;
         end if;
      end;
   end Get_Dbg_Type_Id;

   function Begin_Dbg_Proc
     (Ctx       : Context;
      Ada_Name  : String;
      Link_Sym  : String;
      Node      : TREE;
      Spec_Node : TREE;
      Is_Func   : Boolean;
      Ret_Comp  : Boolean;
      Ret_Type  : TREE) return String
   is
      N       : Natural;
      FT_Id   : Unbounded_String;
      SP_Id   : Unbounded_String;
      Ret_Str : Unbounded_String := To_Unbounded_String ("void");
      P_Buf   : Unbounded_String;
      First_P : Boolean := True;
      Line    : Natural := 1;
      Col     : Natural := 1;
      Valid   : Boolean := False;
      Link_S  : Unbounded_String;
   begin
      if not Ctx.Emit_Debug then
         Ctx.Cur_Dbg_Scope := Null_Unbounded_String;
         return "";
      end if;
      N := Ctx.Dbg_Counter;
      Ctx.Dbg_Counter := N + 1;
      FT_Id := To_Unbounded_String ("!t_fn_" & Img (N));
      SP_Id := To_Unbounded_String ("!sp_" & Img (N));
      if Is_Func and then not Ret_Comp and then not Is_Void_Tree (Ret_Type) then
         Ret_Str := To_Unbounded_String (Get_Dbg_Type_Id (Ctx, Ret_Type));
      end if;
      if not Is_Void_Tree (Spec_Node) and then not Is_Void_Tree (D (AS_PARAM_S, Spec_Node)) then
         declare
            PL : SEQ_TYPE := LIST (D (AS_PARAM_S, Spec_Node));
            P  : TREE;
         begin
            while not IS_EMPTY (PL) loop
               POP (PL, P);
               declare
                  NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, P));
                  PID : TREE;
               begin
                  while not IS_EMPTY (NS) loop
                     POP (NS, PID);
                     declare
                        DT : constant String := Get_Dbg_Type_Id (Ctx, Subst_Tree (Ctx, D (SM_OBJ_TYPE, PID)));
                     begin
                        if not First_P then
                           Append (P_Buf, ", ");
                        end if;
                        First_P := False;
                        Append (P_Buf, DT);
                     end;
                  end loop;
               end;
            end loop;
         end;
      end if;
      Pir_Emit.Add_Dbg_Decl
        (Ctx.E, To_String (FT_Id),
         ".dbg_proc_type " & To_String (FT_Id) & ", ret=" & To_String (Ret_Str) &
         ", params=(" & To_String (P_Buf) & ")");
      Get_Source_Pos (Node, Line, Col, Valid);
      if not Valid or else Line = 0 then
         Line := 1;
      end if;
      if Link_Sym'Length > 0 and then Link_Sym (Link_Sym'First) = '@' then
         Link_S := To_Unbounded_String (Link_Sym (Link_Sym'First + 1 .. Link_Sym'Last));
      else
         Link_S := To_Unbounded_String (Link_Sym);
      end if;
      Pir_Emit.Add_Dbg_Decl
        (Ctx.E, To_String (SP_Id),
         ".dbg_proc " & To_String (SP_Id) &
         ", name=""" & Escape_Pir_String (Ada_Name) &
         """, link=""" & Escape_Pir_String (To_String (Link_S)) &
         """, file=0, line=" & Img (Line) &
         ", type=" & To_String (FT_Id) & ", scope=!cu0");
      Ctx.Cur_Dbg_Scope := SP_Id;
      return ", !dbg " & To_String (SP_Id);
   end Begin_Dbg_Proc;

   procedure Emit_Dbg_Loc (Ctx : Context; Node : TREE) is
      Line  : Natural := 0;
      Col   : Natural := 1;
      Valid : Boolean := False;
   begin
      if not Ctx.Emit_Debug or else Length (Ctx.Cur_Dbg_Scope) = 0 then
         return;
      end if;
      Get_Source_Pos (Node, Line, Col, Valid);
      if Valid and then Line > 0 then
         Pir_Emit.Emit_Loc (Ctx.E, 0, Line, Col, To_String (Ctx.Cur_Dbg_Scope));
      end if;
   end Emit_Dbg_Loc;

   procedure Emit_Dbg_Var
     (Ctx         : Context;
      Var_Id      : TREE;
      Ada_Type    : TREE;
      Slot_Or_Val : String;
      Is_Addr     : Boolean;
      Arg_Idx     : Natural := 0)
   is
      N     : Natural;
      V_Id  : Unbounded_String;
      Line  : Natural := 1;
      Col   : Natural := 1;
      Valid : Boolean := False;
   begin
      if not Ctx.Emit_Debug or else Length (Ctx.Cur_Dbg_Scope) = 0
        or else Is_Void_Tree (Var_Id)
        or else Slot_Or_Val'Length = 0
      then
         return;
      end if;
      if Slot_Or_Val (Slot_Or_Val'First) /= '%' then
         return;
      end if;
      declare
         VName : constant String := Sym_Name (Var_Id);
      begin
         if VName'Length = 0 then
            return;
         end if;
         N := Ctx.Dbg_Counter;
         Ctx.Dbg_Counter := N + 1;
         V_Id := To_Unbounded_String ("!v_" & Img (N));
         Get_Source_Pos (Var_Id, Line, Col, Valid);
         if not Valid or else Line = 0 then
            Line := 1;
         end if;
         declare
            DTy      : constant String := Get_Dbg_Type_Id (Ctx, Ada_Type);
            Arg_Part : constant String := A83_Strings.Sel_Str (Arg_Idx > 0, ", arg=" & Img (Arg_Idx), "");
         begin
            Pir_Emit.Add_Dbg_Decl
              (Ctx.E, To_String (V_Id),
               ".dbg_var " & To_String (V_Id) &
               ", name=""" & Escape_Pir_String (VName) &
               """, type=" & DTy &
               ", file=0, line=" & Img (Line) &
               ", scope=" & To_String (Ctx.Cur_Dbg_Scope) & Arg_Part);
            if Is_Addr then
               Emit_Entry_Alloca (Ctx.E, ".dbg_declare " & To_String (V_Id) & ", " & Slot_Or_Val);
            else
               Emit_Inst (Ctx.E, ".dbg_value " & To_String (V_Id) & ", " & Slot_Or_Val);
            end if;
         end;
      end;
   end Emit_Dbg_Var;

   function Mangle_Subp_Name
     (Ctx        : Context;
      Subp_Id    : TREE;
      Spec_Node  : TREE;
      Is_Subunit : Boolean := False) return String
   is
      Can  : constant TREE := Canonical_Def (Subp_Id);
      Base : constant String := Qualified_Ada_Name (Can);
      Sig  : Unbounded_String := To_Unbounded_String ("@ada__" & Base);

      function Ada_Type_Tag (T : TREE) return String is
         BT  : constant TREE := Base_Of_Type (Ctx, Subst_Resolve_Type (Ctx, T));
         TI  : constant Type_Info := Get_Type_Info (Ctx, T);
         Src : TREE := CONST_VOID;
      begin
         if not Is_Void_Tree (BT) and then (KIND (BT) in CLASS_NON_TASK or else KIND (BT) = DN_TASK_SPEC) then
            Src := D (XD_SOURCE_NAME, BT);
         end if;
         if not Is_Void_Tree (Src) then
            declare
               QN : constant String := Qualified_Ada_Name (Src);
            begin
               if QN'Length > 0 then
                  return QN;
               end if;
            end;
         end if;
         if TI.Kind = TK_Scalar then
            return To_String (TI.Pir_Type);
         elsif TI.Kind = TK_Record then
            return "rec";
         elsif TI.Kind = TK_Unconstrained_Array then
            return "uarr" & Img (TI.NDims);
         else
            return "arr";
         end if;
      end Ada_Type_Tag;
      function Build_Sig_Suffix (SNode : TREE) return String is
         Buf : Unbounded_String;
      begin
         if Is_Void_Tree (SNode) then
            return "";
         end if;
         declare
            PS : constant TREE := D (AS_PARAM_S, SNode);
            PL : SEQ_TYPE;
            P  : TREE;
         begin
            if not Is_Void_Tree (PS) then
               PL := LIST (PS);
               while not IS_EMPTY (PL) loop
                  POP (PL, P);
                  declare
                     NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, P));
                     PID : TREE;
                  begin
                     while not IS_EMPTY (NS) loop
                        POP (NS, PID);
                        declare
                           PT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, PID));
                        begin
                           Append (Buf, "__p_" & Ada_Type_Tag (PT));
                        end;
                     end loop;
                  end;
               end loop;
            end if;
         end;
         if KIND (SNode) = DN_FUNCTION_SPEC then
            declare
               RDef : constant TREE := Get_Name_Defn (D (AS_NAME, SNode));
               RT   : TREE := CONST_VOID;
            begin
               if not Is_Void_Tree (RDef) then
                  RT := Subst_Tree (Ctx, D (SM_TYPE_SPEC, RDef));
               end if;
               Append (Buf, "__ret_" & Ada_Type_Tag (RT));
            end;
         end if;
         return To_String (Buf);
      end Build_Sig_Suffix;
   begin
      if Is_C_Interfaced (Can) then
         return "@" & C_Import_Name (Can);
      end if;
      declare
         Exp_N : constant String := Get_C_Export_Name (Ctx, Can);
      begin
         if Exp_N'Length > 0 then
            return "@" & Exp_N;
         end if;
      end;
      declare
         My_Sfx : constant String := Build_Sig_Suffix (Spec_Node);
      begin
         Append (Sig, My_Sfx);
         -- P6-W7.7: Disambiguate colliding overloads in library generic instantiations
         -- (e.g. `Foo (A : T)` and `Foo (B : Integer)` instantiated with `T => Integer`) deterministically!
         if Is_Library_Level (Can) and then KIND (Can) in CLASS_SOURCE_NAME then
            declare
               Reg : constant TREE := D (XD_REGION, Can);
            begin
               if not Is_Void_Tree (Reg) and then KIND (Reg) = DN_PACKAGE_ID
                 and then not Is_Void_Tree (D (SM_SPEC, Reg))
                 and then KIND (D (SM_SPEC, Reg)) = DN_PACKAGE_SPEC
               then
                  declare
                     My_Sym  : constant String := Sym_Name (Can);
                     Ord     : Natural := 0;
                     Reached : Boolean := False;

                     procedure Count_In_List (DS : TREE) is
                        DL : SEQ_TYPE;
                        It : TREE;
                     begin
                        if Reached or else Is_Void_Tree (DS) then return; end if;
                        DL := LIST (DS);
                        while not IS_EMPTY (DL) and then not Reached loop
                           POP (DL, It);
                           if KIND (It) = DN_SUBPROG_ENTRY_DECL then
                              declare
                                 CID : constant TREE := Canonical_Def (D (AS_SOURCE_NAME, It));
                              begin
                                 if CID = Can then
                                    Reached := True;
                                 elsif not Is_Void_Tree (CID) and then KIND (CID) /= DN_GENERIC_ID
                                   and then Sym_Name (CID) = My_Sym
                                 then
                                    declare
                                       CSpec : TREE;
                                    begin
                                       if not Is_Void_Tree (D (AS_HEADER, It)) then
                                          CSpec := D (AS_HEADER, It);
                                       else
                                          CSpec := D (SM_SPEC, CID);
                                       end if;
                                       if Build_Sig_Suffix (CSpec) = My_Sfx then
                                          Ord := Ord + 1;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;
                        end loop;
                     end Count_In_List;
                  begin
                     Count_In_List (D (AS_DECL_S1, D (SM_SPEC, Reg)));
                     Count_In_List (D (AS_DECL_S2, D (SM_SPEC, Reg)));
                     if Reached and then Ord > 0 then
                        Append (Sig, "__ov" & Img (Ord));
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
      -- Disambiguate any non-library-level subprogram (except separate subunits, which link across .o files!)
      if not Is_Library_Level (Can) and then not Is_Subunit then
         Append (Sig, "_" & Tree_Key_Str (Can));
         if Length (Ctx.Gen_Inst_Tag) > 0 then
            Append (Sig, To_String (Ctx.Gen_Inst_Tag));
         end if;
      end if;
      declare
         Full   : constant String := To_String (Sig);
         GI_Sfx : constant String :=
           A83_Strings.Sel_Str (not Is_Library_Level (Can) and then not Is_Subunit, To_String (Ctx.Gen_Inst_Tag), "");
      begin
         -- Cap very long symbol names (> 96 chars) deterministically with shared 64-bit FNV-1a hash
         return Ada_Sym_Util.Cap_Pir_Sym (Full, Suffix => GI_Sfx);
      end;
   end Mangle_Subp_Name;

   function Has_Active_Handler (Ctx : Context) return Boolean is
   begin
      if Handler_Vecs.Is_Empty (Ctx.Handlers) then
         return False;
      end if;
      for I in reverse 0 .. Natural (Handler_Vecs.Length (Ctx.Handlers)) - 1 loop
         if not Handler_Vecs.Element (Ctx.Handlers, I).In_Handler then
            return True;
         end if;
      end loop;
      return False;
   end Has_Active_Handler;

   function Has_User_Handler (Ctx : Context) return Boolean is
   begin
      if Handler_Vecs.Is_Empty (Ctx.Handlers) then
         return False;
      end if;
      for I in reverse 0 .. Natural (Handler_Vecs.Length (Ctx.Handlers)) - 1 loop
         declare
            HE : constant Handler_Entry := Handler_Vecs.Element (Ctx.Handlers, I);
         begin
            if not HE.In_Handler and then not HE.Is_Cleanup then
               return True;
            end if;
         end;
      end loop;
      return False;
   end Has_User_Handler;

   function Active_Handler_Label (Ctx : Context) return String is
   begin
      for I in reverse 0 .. Natural (Handler_Vecs.Length (Ctx.Handlers)) - 1 loop
         if not Handler_Vecs.Element (Ctx.Handlers, I).In_Handler then
            return To_String (Handler_Vecs.Element (Ctx.Handlers, I).Handler_Label);
         end if;
      end loop;
      return "";
   end Active_Handler_Label;

   procedure Emit_Raise_Reg (Ctx : Context; Exn_Reg : String) is
   begin
      if Has_Active_Handler (Ctx) then
         Emit_Term (Ctx.E, "jmp " & Active_Handler_Label (Ctx) & "(" & Exn_Reg & ")");
      else
         Emit_Term (Ctx.E, "resume " & Exn_Reg);
      end if;
   end Emit_Raise_Reg;

   procedure Emit_Raise_Tag (Ctx : Context; Tag_Sym : String) is
      R : constant String := Next_Reg (Ctx.E, "exc");
   begin
      Emit_Inst (Ctx.E, R & " = addr " & Tag_Sym);
      Emit_Raise_Reg (Ctx, R);
   end Emit_Raise_Tag;

   procedure Emit_Call_Or_Invoke
     (Ctx       : Context;
      Func_Sym  : String;
      Args_Str  : String;
      Ret_Type  : String;
      Res_Reg   : out Unbounded_String;
      Nounwind  : Boolean := False)
   is
   begin
      Res_Reg := Null_Unbounded_String;
      -- Never resurrect dead code after a terminator (would create a zero-predecessor parameterized block!)
      if Is_Terminated (Ctx.E) then
         if Ret_Type'Length > 0 and then Ret_Type /= "void" then
            if Ret_Type = "ptr" then
               Res_Reg := To_Unbounded_String ("0");
            elsif Ret_Type = "f32" or else Ret_Type = "f64" then
               Res_Reg := To_Unbounded_String ("0.0");
            else
               Res_Reg := To_Unbounded_String ("0");
            end if;
         end if;
         return;
      end if;
      declare
         Is_NW   : constant Boolean := Nounwind or else Pir_Emit.Is_Nounwind_Sym (Ctx.E, Func_Sym);
         NW_Flag : constant String := A83_Strings.Sel_Str (Is_NW, " [nounwind]", "");
      begin
         if Has_Active_Handler (Ctx) and then not Is_NW then
            declare
               Ok_Lbl  : constant String := Next_Label (Ctx.E, "ok");
               Hdl_Lbl : constant String := Active_Handler_Label (Ctx);
            begin
               if Ret_Type'Length = 0 or else Ret_Type = "void" then
                  Emit_Term (Ctx.E,
                    "invoke " & Func_Sym & "(" & Args_Str & "), then " & Ok_Lbl &
                    ", unwind " & Hdl_Lbl & "(exn)");
                  Emit_Label (Ctx.E, Ok_Lbl);
               else
                  declare
                     R : constant String := Next_Reg (Ctx.E, "rv");
                  begin
                     Emit_Term (Ctx.E,
                       "invoke " & Func_Sym & "(" & Args_Str & "), then " & Ok_Lbl &
                       "(ret), unwind " & Hdl_Lbl & "(exn)");
                     Emit_Label (Ctx.E, Ok_Lbl, R & ": " & Ret_Type);
                     Res_Reg := To_Unbounded_String (R);
                  end;
               end if;
            end;
         else
            if Ret_Type'Length = 0 or else Ret_Type = "void" then
               Emit_Inst (Ctx.E, "call " & Func_Sym & "(" & Args_Str & ")" & NW_Flag);
            else
               declare
                  R : constant String := Next_Reg (Ctx.E, "rv");
               begin
                  Emit_Inst (Ctx.E, R & " = call " & Func_Sym & "(" & Args_Str & ")" & NW_Flag);
                  Res_Reg := To_Unbounded_String (R);
               end;
            end if;
         end if;
      end;
   end Emit_Call_Or_Invoke;

   function Record_Has_Default_Discs (Ctx : Context; Raw_T : TREE) return Boolean is
      BT : constant TREE := Subst_Base_Type (Ctx, Raw_T);
      DS : TREE;
   begin
      if Is_Void_Tree (BT) then
         return False;
      end if;
      if KIND (BT) = DN_RECORD or else KIND (BT) = DN_PRIVATE or else KIND (BT) = DN_L_PRIVATE then
         DS := D (SM_DISCRIMINANT_S, BT);
         if not Is_Void_Tree (DS) and then not IS_EMPTY (LIST (DS)) then
            declare
               DL : SEQ_TYPE := LIST (DS);
               DD : TREE;
            begin
               POP (DL, DD);
               if KIND (DD) = DN_DSCRMT_DECL then
                  if not Is_Void_Tree (D (AS_EXP, DD)) then
                     return True;
                  end if;
                  declare
                     NS  : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, DD));
                     DID : TREE;
                  begin
                     if not IS_EMPTY (NS) then
                        POP (NS, DID);
                        return not Is_Void_Tree (D (SM_INIT_EXP, DID));
                     end if;
                  end;
               end if;
            end;
         end if;
      end if;
      return False;
   end Record_Has_Default_Discs;

   function Needs_Constrained_Param (Ctx : Context; Raw_T : TREE; Mode : NODE_NAME) return Boolean is
      TS : constant TREE := Subst_Resolve_Type (Ctx, Raw_T);
   begin
      if (Mode /= DN_OUT and then Mode /= DN_IN_OUT) or else Is_Void_Tree (TS) then
         return False;
      end if;
      if (KIND (TS) = DN_RECORD or else KIND (TS) = DN_PRIVATE or else KIND (TS) = DN_L_PRIVATE) then
         return Record_Has_Default_Discs (Ctx, TS);
      end if;
      return False;
   end Needs_Constrained_Param;

   function Explicit_Field_Align (FE : Field_Entry; Nat_Align : Natural) return Natural is
   begin
      if FE.Has_Explicit_Offset then
         return 1;
      end if;
      return Max_Nat (1, Nat_Align);
   end Explicit_Field_Align;

   function Param_Contains_Task (Ctx : Context; Raw_T : TREE) return Boolean is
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
      return Check_Task (Raw_T, 0);
   end Param_Contains_Task;

   function Build_Param_Sig
     (Ctx            : Context;
      Spec_Node      : TREE;
      Needs_SL       : Boolean;
      Ret_Comp       : Boolean;
      Ret_Type       : TREE;
      With_Names     : Boolean;
      Is_C_Interface : Boolean := False) return String
   is
      Buf   : Unbounded_String;
      First : Boolean := True;

      procedure Add_P (Name : String; Ty : String) is
      begin
         if not First then
            Append (Buf, ", ");
         end if;
         First := False;
         if With_Names then
            Append (Buf, Name & ": " & Ty);
         else
            Append (Buf, Ty);
         end if;
      end Add_P;
   begin
      if Needs_SL and then not Is_C_Interface then
         Add_P ("%__sl", "ptr");
      end if;
      if Ret_Comp then
         if Is_C_Interface then
            declare
               RTI : constant Type_Info := Get_Type_Info (Ctx, Ret_Type);
            begin
               if RTI.Kind = TK_Unconstrained_Array
                 or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic)
               then
                  Add_P ("%__ret", "retbuf(" & Get_Arr_Desc_Type (Ctx, RTI.NDims) & ") noalias");
               elsif RTI.Kind = TK_Record or else RTI.Kind = TK_Constrained_Array then
                  Add_P ("%__ret", "retbuf(" & To_String (RTI.Pir_Type) & ") noalias");
               end if;
            end;
         else
            Add_P ("%__ret", "ptr noalias");
         end if;
      end if;
      if not Is_Void_Tree (Spec_Node) then
         declare
            PS  : constant TREE := D (AS_PARAM_S, Spec_Node);
            PL  : SEQ_TYPE;
            P   : TREE;
            Idx : Natural := 0;
         begin
            if not Is_Void_Tree (PS) then
               PL := LIST (PS);
               while not IS_EMPTY (PL) loop
                  POP (PL, P);
                  declare
                     Mode : constant NODE_NAME := KIND (P);
                     NS   : SEQ_TYPE := LIST (D (AS_SOURCE_NAME_S, P));
                     PID  : TREE;
                  begin
                     while not IS_EMPTY (NS) loop
                        POP (NS, PID);
                        declare
                           PT : constant TREE := Subst_Tree (Ctx, D (SM_OBJ_TYPE, PID));
                           TI : constant Type_Info := Get_Type_Info (Ctx, PT);
                           PN : constant String := "%p_" & Sanitize_Ident (Sym_Name (PID)) & "_" & Img (Idx);
                        begin
                           if TI.Kind = TK_Unconstrained_Array
                             or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                           then
                              -- LRM 6.2(5-7): non-task OUT/IN OUT composite params may be passed by copy
                              -- or reference; aliasing that affects behavior is erroneous.
                              if not Is_C_Interface
                                and then (Mode = DN_OUT or else Mode = DN_IN_OUT)
                                and then not Param_Contains_Task (Ctx, PT)
                              then
                                 Add_P (PN & "_ptr", "ptr noalias");
                              else
                                 Add_P (PN & "_ptr", "ptr");
                              end if;
                              if not Is_C_Interface then
                                 for D_Idx in 1 .. TI.NDims loop
                                    Add_P (PN & "_f" & Img (D_Idx), "i64");
                                    Add_P (PN & "_l" & Img (D_Idx), "i64");
                                 end loop;
                              end if;
                           elsif TI.Kind = TK_Record or else TI.Kind = TK_Constrained_Array then
                              if Is_C_Interface and then Mode = DN_IN and then TI.Kind = TK_Record then
                                 Add_P (PN, "byval(" & To_String (TI.Pir_Type) & ") noalias");
                              elsif not Is_C_Interface
                                and then (Mode = DN_OUT or else Mode = DN_IN_OUT)
                                and then not Param_Contains_Task (Ctx, PT)
                              then
                                 Add_P (PN, "ptr noalias");
                              else
                                 Add_P (PN, "ptr");
                              end if;
                              if not Is_C_Interface and then Needs_Constrained_Param (Ctx, PT, Mode) then
                                 Add_P (PN & "_con", "i8");
                              end if;
                           elsif Mode = DN_OUT or else Mode = DN_IN_OUT then
                              if not Is_C_Interface and then not Is_Task_Type (Subst_Resolve_Type (Ctx, PT)) then
                                 Add_P (PN, "ptr noalias");
                              else
                                 Add_P (PN, "ptr");
                              end if;
                           else
                              if Is_C_Interface then
                                 Add_P (PN, To_String (TI.Pir_Type) & C_Param_Ext_Attr (Ctx, PT));
                              else
                                 Add_P (PN, To_String (TI.Pir_Type));
                              end if;
                           end if;
                           Idx := Idx + 1;
                        end;
                     end loop;
                  end;
               end loop;
            end if;
         end;
      end if;
      return To_String (Buf);
   end Build_Param_Sig;

   procedure Ensure_Extern_Subp (Ctx : Context; Subp_Id : TREE; Info : Subp_Info) is
      Sym : constant String := To_String (Info.Pir_Name);
      Ret : Unbounded_String;
      Is_C : constant Boolean := Info.Is_C_Interface or else Info.Is_C_Export or else Is_C_Interfaced (Subp_Id);
      Params : constant String :=
        Build_Param_Sig (Ctx, Info.Spec_Node, (not Is_C) and then Info.Needs_SL, Info.Ret_Composite, Info.Ret_Type, True, Is_C_Interface => Is_C);
      CC  : constant String := A83_Strings.Sel_Str (Is_C, """c""", """internal""");
      Ret_Attr : Unbounded_String;
   begin
      if Has_Symbol (Ctx.E, Sym) then
         return;
      end if;
      if not Info.Is_Function then
         Ret := To_Unbounded_String ("void");
      elsif Info.Ret_Composite then
         Ret := To_Unbounded_String ("void");
      else
         Ret := Get_Type_Info (Ctx, Info.Ret_Type).Pir_Type;
         if Is_C then
            Ret_Attr := To_Unbounded_String (C_Ret_Ext_Attr (Ctx, Info.Ret_Type));
         end if;
      end if;
      if Is_C then
         declare
            Sig_Tys : constant String :=
              "(" & Build_Param_Sig (Ctx, Info.Spec_Node, False, Info.Ret_Composite, Info.Ret_Type, False, Is_C_Interface => True)
              & ") : " & To_String (Ret) & To_String (Ret_Attr);
         begin
            Str_Str_Maps.Include (Ctx.C_Extern_Sigs, To_Unbounded_String (Sym), To_Unbounded_String (Sig_Tys));
         end;
      end if;
      Add_Extern_Func (Ctx.E, Sym,
        ".proc extern " & Sym & " (" & Params & ") : " & To_String (Ret) & ", cc " & CC & To_String (Ret_Attr));
   end Ensure_Extern_Subp;

   -- Centralized static-link chain walker: returns the frame pointer & Frame_Type of Target_Owner
   procedure Walk_Static_Link
     (Ctx           : Context;
      Target_Owner  : Unsigned_32;
      Hoist_Entry   : Boolean;
      Found         : out Boolean;
      Frame_Ptr     : out Unbounded_String;
      Frame_Type    : out Unbounded_String;
      Require_Frame : Boolean := True)
   is
      Cur_K : Unsigned_32 := Ctx.Cur_Subp_Key;
      SL    : Unbounded_String := Ctx.Cur_SL_Reg;
   begin
      Found := False;
      Frame_Ptr := Null_Unbounded_String;
      Frame_Type := Null_Unbounded_String;
      if Length (SL) = 0 or else Target_Owner = 0 then
         return;
      end if;
      for Hop in 1 .. 32 loop
         exit when not Subp_Maps.Contains (Ctx.Subps, Cur_K);
         declare
            SI       : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Cur_K);
            Parent_K : constant Unsigned_32 := SI.Parent_Subp;
         begin
            if Parent_K = Target_Owner then
               if not Require_Frame then
                  Found := True;
                  Frame_Ptr := SL;
                  return;
               elsif Subp_Maps.Contains (Ctx.Subps, Parent_K) then
                  declare
                     PI : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Parent_K);
                  begin
                     if PI.Has_Frame and then Length (PI.Frame_Type) > 0 then
                        Found := True;
                        Frame_Ptr := SL;
                        Frame_Type := PI.Frame_Type;
                     end if;
                  end;
               end if;
               return;
            end if;
            exit when Parent_K = 0 or else not Subp_Maps.Contains (Ctx.Subps, Parent_K);
            declare
               PI : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Parent_K);
            begin
               exit when Length (PI.Frame_Type) = 0 or else (Require_Frame and then not PI.Has_Frame);
               declare
                  FP  : constant String := Next_Reg (Ctx.E, "slp");
                  NSL : constant String := Next_Reg (Ctx.E, "sl");
                  I1  : constant String := FP & " = field_ptr " & To_String (PI.Frame_Type) & ", " & To_String (SL) & ", 0";
                  I2  : constant String := NSL & " = load.ptr " & FP & ", align " & Al_Ptr (Ctx);
               begin
                  if Hoist_Entry then
                     Emit_Entry_Alloca (Ctx.E, I1);
                     Emit_Entry_Alloca (Ctx.E, I2);
                  else
                     Emit_Inst (Ctx.E, I1);
                     Emit_Inst (Ctx.E, I2);
                  end if;
                  SL := To_Unbounded_String (NSL);
                  Cur_K := Parent_K;
               end;
            end;
         end;
      end loop;
   end Walk_Static_Link;

   function Emit_Var_Addr (Ctx : Context; V : Var_Info) return String is
   begin
      if V.Kind = VK_Global
        and then (V.Owner_Subp = 0 or else V.Owner_Subp = Ctx.Cur_Subp_Key or else V.Captured_Slot <= 0)
      then
         return Emit_Sym_Addr (Ctx, To_String (V.Pir_Name), V.Is_Display_Sym, "ga");
      elsif V.Kind = VK_Global_Ptr
        and then (V.Owner_Subp = 0 or else V.Owner_Subp = Ctx.Cur_Subp_Key or else V.Captured_Slot <= 0)
      then
         declare
            GA : constant String := Emit_Sym_Addr (Ctx, To_String (V.Pir_Name), V.Is_Display_Sym, "gpa");
            LP : constant String := Next_Reg (Ctx.E, "gpl");
         begin
            Emit_Inst (Ctx.E, LP & " = load.ptr " & GA & ", align " & Al_Ptr (Ctx));
            return LP;
         end;
      elsif V.Kind = VK_Local_Ptr
        and then (V.Owner_Subp = Ctx.Cur_Subp_Key or else V.Owner_Subp = 0 or else V.Captured_Slot <= 0)
      then
         declare
            LP : constant String := Next_Reg (Ctx.E, "lpl");
         begin
            Emit_Inst (Ctx.E, LP & " = load.ptr " & To_String (V.Pir_Name) & ", align " & Al_Ptr (Ctx));
            return LP;
         end;
      elsif V.Owner_Subp = Ctx.Cur_Subp_Key or else V.Owner_Subp = 0 or else V.Captured_Slot <= 0 then
         return To_String (V.Pir_Name);
      else
         -- Hoist & cache uplevel variable address load in .entry (collision-free 64-bit key)
         declare
            Cache_Key : constant Unsigned_64 :=
              U64_From_Halves (V.Owner_Subp, Unsigned_32 (V.Captured_Slot));
            Found     : Boolean;
            F_Ptr, F_Ty : Unbounded_String;
         begin
            if U64_Str_Maps.Contains (Ctx.Uplevel_Cache, Cache_Key) then
               declare
                  Cached : constant String := To_String (U64_Str_Maps.Element (Ctx.Uplevel_Cache, Cache_Key));
               begin
                  if V.Kind = VK_Local_Ptr then
                     declare
                        LP : constant String := Next_Reg (Ctx.E, "ulpl");
                     begin
                        Emit_Inst (Ctx.E, LP & " = load.ptr " & Cached & ", align " & Al_Ptr (Ctx));
                        return LP;
                     end;
                  end if;
                  return Cached;
               end;
            end if;
            Walk_Static_Link (Ctx, V.Owner_Subp, Hoist_Entry => True, Found => Found, Frame_Ptr => F_Ptr, Frame_Type => F_Ty);
            if Found then
               declare
                  FP : constant String := Next_Reg (Ctx.E, "ufp");
                  VA : constant String := Next_Reg (Ctx.E, "uva");
               begin
                  Emit_Entry_Alloca (Ctx.E,
                    FP & " = field_ptr " & To_String (F_Ty) & ", " &
                    To_String (F_Ptr) & ", " & Img (V.Captured_Slot));
                  Emit_Entry_Alloca (Ctx.E, VA & " = load.ptr " & FP & ", align " & Al_Ptr (Ctx));
                  U64_Str_Maps.Include (Ctx.Uplevel_Cache, Cache_Key, To_Unbounded_String (VA));
                  if V.Kind = VK_Local_Ptr then
                     declare
                        LP : constant String := Next_Reg (Ctx.E, "ulpl");
                     begin
                        Emit_Inst (Ctx.E, LP & " = load.ptr " & VA & ", align " & Al_Ptr (Ctx));
                        return LP;
                     end;
                  end if;
                  return VA;
               end;
            end if;
         end;
         return To_String (V.Pir_Name);
      end if;
   end Emit_Var_Addr;

   function Emit_Captured_Slot_Ptr (Ctx : Context; Owner_Subp : Unsigned_32; Slot : Integer) return String is
      Found       : Boolean;
      F_Ptr, F_Ty : Unbounded_String;
   begin
      if Owner_Subp = Ctx.Cur_Subp_Key and then Length (Ctx.Cur_Frame_Reg) > 0
        and then Subp_Maps.Contains (Ctx.Subps, Owner_Subp)
      then
         declare
            SI : constant Subp_Info := Subp_Maps.Element (Ctx.Subps, Owner_Subp);
            FP : constant String := Next_Reg (Ctx.E, "csp");
         begin
            Emit_Inst (Ctx.E, FP & " = field_ptr " & To_String (SI.Frame_Type) & ", " &
              To_String (Ctx.Cur_Frame_Reg) & ", " & Img (Slot));
            return FP;
         end;
      end if;
      if Slot <= 0 then
         return "0";
      end if;
      Walk_Static_Link (Ctx, Owner_Subp, Hoist_Entry => True, Found => Found, Frame_Ptr => F_Ptr, Frame_Type => F_Ty);
      if Found then
         declare
            FP : constant String := Next_Reg (Ctx.E, "csp");
         begin
            Emit_Entry_Alloca (Ctx.E,
              FP & " = field_ptr " & To_String (F_Ty) & ", " &
              To_String (F_Ptr) & ", " & Img (Slot));
            return FP;
         end;
      end if;
      return "0";
   end Emit_Captured_Slot_Ptr;

   function Emit_Parent_Frame_Ptr
     (Ctx          : Context;
      Target_Owner : Unsigned_32) return String
   is
      Found       : Boolean;
      F_Ptr, F_Ty : Unbounded_String;
   begin
      if Target_Owner = 0 then
         return "0";
      end if;
      if Target_Owner = Ctx.Cur_Subp_Key then
         if Length (Ctx.Cur_Frame_Reg) > 0 then
            return To_String (Ctx.Cur_Frame_Reg);
         else
            return "0";
         end if;
      end if;
      Walk_Static_Link (Ctx, Target_Owner, Hoist_Entry => False,
        Found => Found, Frame_Ptr => F_Ptr, Frame_Type => F_Ty, Require_Frame => False);
      if Length (F_Ty) = 0 then
         null;
      end if;
      if Found then
         return To_String (F_Ptr);
      else
         return "0";
      end if;
   end Emit_Parent_Frame_Ptr;

   procedure Unwrap_Subp_Def
     (Ctx         : Context;
      Def         : in out TREE;
      Attr_Rename : out TREE)
   is
   begin
      Attr_Rename := CONST_VOID;
      for Unwrap_Step in 1 .. 16 loop
         exit when Is_Void_Tree (Def) or else KIND (Def) not in CLASS_SUBPROG_NAME;
         declare
            UD : TREE := D (SM_UNIT_DESC, Def);
         begin
            if Is_Void_Tree (UD) and then Tree_Maps.Contains (Ctx.Subp_Renames, Tree_Key (Def)) then
               UD := Tree_Maps.Element (Ctx.Subp_Renames, Tree_Key (Def));
            end if;
            exit when Is_Void_Tree (UD);
            if KIND (UD) = DN_DERIVED_SUBPROG then
               Def := Canonical_Def (Subst_Tree (Ctx, D (SM_DERIVABLE, UD)));
            elsif KIND (UD) = DN_RENAMES_UNIT then
               declare
                  RN : constant TREE := D (AS_NAME, UD);
               begin
                  exit when Is_Void_Tree (RN);
                  if KIND (RN) = DN_ATTRIBUTE then
                     Attr_Rename := RN;
                     exit;
                  end if;
                  Def := Canonical_Def (Subst_Tree (Ctx, Get_Name_Defn (RN)));
               end;
            else
               exit;
            end if;
         end;
      end loop;
   end Unwrap_Subp_Def;

   function Resolve_Or_Register_Subp (Ctx : Context; Def : TREE) return Subp_Info is
      Key : constant Unsigned_32 := Tree_Key (Def);
      SI  : Subp_Info;
   begin
      if Subp_Maps.Contains (Ctx.Subps, Key) then
         SI := Subp_Maps.Element (Ctx.Subps, Key);
         if not Is_Void_Tree (D (SM_INTERFACE, Def)) then
            SI.Is_C_Interface := Is_C_Interfaced (Def);
            SI.Is_C_Export    := Get_C_Export_Name (Ctx, Def)'Length > 0;
            if SI.Is_C_Interface or else SI.Is_C_Export then
               SI.Needs_SL := False;
            end if;
         end if;
         Ensure_Extern_Subp (Ctx, Def, SI);
      else
         declare
            Spec : constant TREE := D (SM_SPEC, Def);
         begin
            SI.Spec_Node      := Spec;
            SI.Pir_Name       := To_Unbounded_String (Mangle_Subp_Name (Ctx, Def, Spec,
              Is_Subunit => Ctx.In_Subunit and then not Is_Library_Level (Def)));
            SI.Is_Function    := KIND (Spec) = DN_FUNCTION_SPEC;
            SI.Is_C_Interface := Is_C_Interfaced (Def);
            SI.Is_C_Export    := Get_C_Export_Name (Ctx, Def)'Length > 0;
            if SI.Is_C_Interface or else SI.Is_C_Export then
               SI.Needs_SL := False;
            end if;
            if SI.Is_Function then
               declare
                  RDef : constant TREE := Get_Name_Defn (D (AS_NAME, Spec));
               begin
                  if not Is_Void_Tree (RDef) then
                     SI.Ret_Type := Subst_Tree (Ctx, D (SM_TYPE_SPEC, RDef));
                  else
                     SI.Ret_Type := CONST_VOID;
                  end if;
               end;
               declare
                  RTI : constant Type_Info := Get_Type_Info (Ctx, SI.Ret_Type);
               begin
                  SI.Ret_Composite := RTI.Kind /= TK_Scalar;
                  SI.Ret_Uncon_Arr := RTI.Kind = TK_Unconstrained_Array
                    or else (RTI.Kind = TK_Constrained_Array and then RTI.Is_Dynamic);
               end;
            end if;
            Subp_Maps.Insert (Ctx.Subps, Key, SI);
            Ensure_Extern_Subp (Ctx, Def, SI);
         end;
      end if;
      return SI;
   end Resolve_Or_Register_Subp;

   function Cleanup_Depth (Ctx : Context) return Natural is
   begin
      return Natural (Cleanup_Vecs.Length (Ctx.Cleanups));
   end Cleanup_Depth;

   procedure Push_Cleanup (Ctx : Context; Kind : Cleanup_Kind; Reg : String) is
   begin
      Cleanup_Vecs.Append (Ctx.Cleanups, (Kind => Kind, Reg => To_Unbounded_String (Reg)));
   end Push_Cleanup;

   procedure Pop_Cleanup (Ctx : Context; Expected : Cleanup_Kind) is
   begin
      if Cleanup_Vecs.Is_Empty (Ctx.Cleanups) or else Cleanup_Vecs.Last_Element (Ctx.Cleanups).Kind /= Expected then
         raise Program_Error;
      end if;
      Cleanup_Vecs.Delete_Last (Ctx.Cleanups);
   end Pop_Cleanup;

   function Latest_Cleanup_Reg (Ctx : Context; Kind : Cleanup_Kind) return Unbounded_String is
   begin
      if not Cleanup_Vecs.Is_Empty (Ctx.Cleanups) then
         for I in reverse 0 .. Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) - 1 loop
            if Cleanup_Vecs.Element (Ctx.Cleanups, I).Kind = Kind then
               return Cleanup_Vecs.Element (Ctx.Cleanups, I).Reg;
            end if;
         end loop;
      end if;
      return Null_Unbounded_String;
   end Latest_Cleanup_Reg;

   function Needs_Unwind_To
     (Ctx           : Context;
      Target_Depth  : Natural;
      Leave_Masters : Boolean := True;
      Release_SS    : Boolean := True;
      Restore_SP    : Boolean := True) return Boolean
   is
   begin
      if Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) <= Target_Depth then
         return False;
      end if;
      for I in Target_Depth .. Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) - 1 loop
         case Cleanup_Vecs.Element (Ctx.Cleanups, I).Kind is
            when CK_Master  => if Leave_Masters then return True; end if;
            when CK_SS_Mark => if Release_SS    then return True; end if;
            when CK_SP_Mark => if Restore_SP    then return True; end if;
         end case;
      end loop;
      return False;
   end Needs_Unwind_To;

   procedure Emit_Unwind_To
     (Ctx           : Context;
      Target_Depth  : Natural;
      Leave_Masters : Boolean := True;
      Release_SS    : Boolean := True;
      Restore_SP    : Boolean := True)
   is
      SS_Reg : Unbounded_String := Null_Unbounded_String;
      SP_Reg : Unbounded_String := Null_Unbounded_String;
      Dummy  : Unbounded_String;
   begin
      if Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) <= Target_Depth then
         return;
      end if;
      -- Leave masters strictly innermost-to-outermost BEFORE releasing SS or restoring SP
      -- so dependent tasks completing in __ada_master_leave can still access enclosing storage.
      for I in reverse Target_Depth .. Natural (Cleanup_Vecs.Length (Ctx.Cleanups)) - 1 loop
         declare
            CE : constant Cleanup_Entry := Cleanup_Vecs.Element (Ctx.Cleanups, I);
         begin
            case CE.Kind is
               when CK_Master =>
                  if Leave_Masters then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_master_leave", To_String (CE.Reg), "", Dummy, Nounwind => True);
                  end if;
               when CK_SS_Mark =>
                  SS_Reg := CE.Reg;
               when CK_SP_Mark =>
                  SP_Reg := CE.Reg;
            end case;
         end;
      end loop;
      if Release_SS and then Length (SS_Reg) > 0 then
         Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Reg), "", Dummy, Nounwind => True);
      end if;
      if Restore_SP and then Length (SP_Reg) > 0 then
         Emit_Inst (Ctx.E, "stackrestore " & To_String (SP_Reg));
      end if;
   end Emit_Unwind_To;

   function Extract_Immut_Arr_Key (Ctx : Context; Node : TREE) return Unsigned_32 is
      Def   : TREE;
      Obj_T : TREE;
   begin
      if Is_Void_Tree (Node) or else KIND (Node) /= DN_USED_OBJECT_ID then
         return 0;
      end if;
      Def := Canonical_Def (Subst_Tree (Ctx, D (SM_DEFN, Node)));
      if Is_Void_Tree (Def) then
         return 0;
      end if;
      if KIND (Def) /= DN_VARIABLE_ID
        and then KIND (Def) /= DN_CONSTANT_ID
        and then KIND (Def) /= DN_IN_ID
        and then KIND (Def) /= DN_OUT_ID
        and then KIND (Def) /= DN_IN_OUT_ID
      then
         return 0;
      end if;
      Obj_T := Subst_Resolve_Type (Ctx, D (SM_OBJ_TYPE, Def));
      if Is_Void_Tree (Obj_T) or else not Is_Array_Type (Obj_T) then
         return 0;
      end if;
      return Tree_Key (Def);
   end Extract_Immut_Arr_Key;

end Cg_State;
