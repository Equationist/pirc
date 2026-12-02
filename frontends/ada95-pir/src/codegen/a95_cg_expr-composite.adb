-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Records, discriminants, variants, tagged types, extension aggregates,
-- class-wide objects, controlled Initialize/Adjust/Finalize hooks, and allocators.

with Ada.Containers.Vectors;
with Asis;
with Asis.Store; use Asis.Store;
with A95_Sem; use A95_Sem;
with A95_Sem.Types; use A95_Sem.Types;
with A95_Univ;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Call;
with A95_CG_Stmt.Conc;
with Pir_Emit; use Pir_Emit;

package body A95_CG_Expr.Composite is

   use all type Asis.Element_Kinds;
   use all type Asis.Defining_Name_Kinds;
   use all type Asis.Declaration_Kinds;
   use all type Asis.Definition_Kinds;
   use all type Asis.Type_Kinds;
   use all type Asis.Constraint_Kinds;
   use all type Asis.Expression_Kinds;
   use all type Asis.Trait_Kinds;
   use all type A95_Univ.Static_Val_Kind;

   procedure Emit_Guarded_Memmove
     (Ctx     : in out Context;
      Dst_Ptr : String;
      Src_Ptr : String;
      Bytes   : String;
      Align   : Positive);

   -- =========================================================================
   -- Internal Record Component Model & Helpers
   -- =========================================================================

   type Comp_Entry is record
      Def_Node     : Node_Id := Nil_Node_Id; -- A_Defining_Identifier
      Decl_Node    : Node_Id := Nil_Node_Id; -- A_Component_Declaration or A_Discriminant_Specification
      Comp_Type    : Node_Id := Nil_Node_Id;
      Default_Expr : Node_Id := Nil_Node_Id;
      Is_Disc      : Boolean := False;
      In_Variant   : Boolean := False;
      Owner_Rec    : Node_Id := Nil_Node_Id;
   end record;

   package Comp_Vecs is new Ada.Containers.Vectors (Positive, Comp_Entry);

   function Safe_Align (A : Natural) return Positive is
   begin
      if A = 0 then
         return 1;
      else
         return A;
      end if;
   end Safe_Align;

   function Unwrap_Record_Decl (T : Node_Id) return Node_Id is
      Cur : Node_Id := T;
   begin
      if not Node_Valid (Cur) then
         return Nil_Node_Id;
      end if;
      if Is_Class_Wide (Cur) then
         Cur := Specific_Type_Of (Cur);
      end if;
      Cur := Full_Type_Decl (Base_Type_Decl (Cur));
      return Cur;
   end Unwrap_Record_Decl;

   function Get_Parent_Record_Type (Ctx : Context; Rec_Decl : Node_Id) return Node_Id is
      R : constant Node_Rec := Get_Node (Rec_Decl);
   begin
      if not Node_Valid (Rec_Decl) then
         return Nil_Node_Id;
      end if;
      if Has_Sem (Rec_Decl) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Rec_Decl);
         begin
            if Node_Valid (SI.Parent_Tagged) and then SI.Parent_Tagged /= Rec_Decl then
               return Unwrap_Record_Decl (SI.Parent_Tagged);
            end if;
         end;
      end if;
      if Node_Valid (R.C2) then
         declare
            TD : constant Node_Rec := Get_Node (R.C2);
         begin
            if TD.Def_Kind = A_Type_Definition
              and then TD.Type_Kind in A_Derived_Record_Extension_Definition | A_Derived_Type_Definition
              and then Node_Valid (TD.C1)
            then
               declare
                  Sub_R : constant Node_Rec := Get_Node (TD.C1);
                  Mark  : Node_Id := TD.C1;
               begin
                  if Sub_R.Def_Kind = A_Subtype_Indication and then Node_Valid (Sub_R.C1) then
                     Mark := Sub_R.C1;
                  end if;
                  if Node_Valid (Mark) then
                     declare
                        MR : constant Node_Rec := Get_Node (Mark);
                        PT : Node_Id := MR.Sem_Type;
                     begin
                        if not Node_Valid (PT) and then Node_Valid (MR.Sem_Def) then
                           PT := Decl_Of_Def_Name (MR.Sem_Def);
                        elsif not Node_Valid (PT)
                          and then MR.Expr_Kind = A_Selected_Component
                          and then Node_Valid (MR.C2)
                          and then Node_Valid (Get_Node (MR.C2).Sem_Def)
                        then
                           PT := Decl_Of_Def_Name (Get_Node (MR.C2).Sem_Def);
                        end if;
                        if Node_Valid (PT) then
                           declare
                              U : constant Node_Id := Unwrap_Record_Decl (PT);
                           begin
                              if Node_Valid (U) and then U /= Rec_Decl then
                                 return U;
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;
      return Nil_Node_Id;
   end Get_Parent_Record_Type;

   function Resolve_Component_Type (Comp_Decl : Node_Id; Def_Name : Node_Id) return Node_Id is
      DR : constant Node_Rec := Get_Node (Def_Name);
      CR : constant Node_Rec := Get_Node (Comp_Decl);
   begin
      if Node_Valid (DR.Sem_Type) then
         return DR.Sem_Type;
      end if;
      if Node_Valid (CR.Sem_Type) then
         return CR.Sem_Type;
      end if;
      if Node_Valid (CR.C1) then
         declare
            C1R : constant Node_Rec := Get_Node (CR.C1);
            Sub : Node_Id := CR.C1;
         begin
            if Node_Valid (C1R.Sem_Type) then
               return C1R.Sem_Type;
            end if;
            if C1R.Def_Kind = A_Component_Definition and then Node_Valid (C1R.C1) then
               Sub := C1R.C1;
            end if;
            if Node_Valid (Sub) then
               declare
                  SR : constant Node_Rec := Get_Node (Sub);
               begin
                  if Node_Valid (SR.Sem_Type) then
                     return SR.Sem_Type;
                  end if;
                  if SR.Def_Kind = A_Subtype_Indication and then Node_Valid (SR.C1) then
                     declare
                        MR : constant Node_Rec := Get_Node (SR.C1);
                     begin
                        if Node_Valid (MR.Sem_Type) then
                           return MR.Sem_Type;
                        elsif Node_Valid (MR.Sem_Def) then
                           return Decl_Of_Def_Name (MR.Sem_Def);
                        end if;
                     end;
                  elsif Node_Valid (SR.Sem_Def) then
                     return Decl_Of_Def_Name (SR.Sem_Def);
                  end if;
               end;
            end if;
         end;
      end if;
      return Nil_Node_Id;
   end Resolve_Component_Type;

   procedure Collect_From_Comp_List
     (Items      : List_Slice;
      Owner_Rec  : Node_Id;
      In_Variant : Boolean;
      Out_Comps  : in out Comp_Vecs.Vector)
   is
   begin
      for I in 1 .. List_Length (Items) loop
         declare
            It : constant Node_Id  := List_Item (Items, I);
            IR : constant Node_Rec := Get_Node (It);
         begin
            if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
               for K in 1 .. List_Length (IR.L1) loop
                  declare
                     DN : constant Node_Id := List_Item (IR.L1, K);
                  begin
                     Out_Comps.Append
                       ((Def_Node     => DN,
                         Decl_Node    => It,
                         Comp_Type    => Resolve_Component_Type (It, DN),
                         Default_Expr => IR.C2,
                         Is_Disc      => False,
                         In_Variant   => In_Variant,
                         Owner_Rec    => Owner_Rec));
                  end;
               end loop;
            elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
               for V in 1 .. List_Length (IR.L1) loop
                  declare
                     Var_N : constant Node_Id  := List_Item (IR.L1, V);
                     Var_R : constant Node_Rec := Get_Node (Var_N);
                  begin
                     Collect_From_Comp_List (Var_R.L2, Owner_Rec, In_Variant => True, Out_Comps => Out_Comps);
                  end;
               end loop;
            end if;
         end;
      end loop;
   end Collect_From_Comp_List;

   procedure Collect_Own_Components
     (Rec_Decl  : Node_Id;
      Out_Comps : in out Comp_Vecs.Vector;
      Inc_Disc  : Boolean := True)
   is
      R : constant Node_Rec := Get_Node (Rec_Decl);
   begin
      -- Discriminants first
      if Inc_Disc and then Node_Valid (R.C1) and then Get_Node (R.C1).Def_Kind = A_Known_Discriminant_Part then
         declare
            DList : constant List_Slice := Get_Node (R.C1).L1;
         begin
            for I in 1 .. List_Length (DList) loop
               declare
                  DS : constant Node_Id  := List_Item (DList, I);
                  DR : constant Node_Rec := Get_Node (DS);
               begin
                  for K in 1 .. List_Length (DR.L1) loop
                     declare
                        DN : constant Node_Id := List_Item (DR.L1, K);
                     begin
                        Out_Comps.Append
                          ((Def_Node     => DN,
                            Decl_Node    => DS,
                            Comp_Type    => Resolve_Component_Type (DS, DN),
                            Default_Expr => DR.C2,
                            Is_Disc      => True,
                            In_Variant   => False,
                            Owner_Rec    => Rec_Decl));
                     end;
                  end loop;
               end;
            end loop;
         end;
      end if;

      -- Record / extension / protected components
      if Node_Valid (R.C2) then
         declare
            VD : constant Node_Rec := Get_Node (R.C2);
         begin
            if VD.Def_Kind = A_Type_Definition then
               if VD.Type_Kind in A_Record_Type_Definition | A_Tagged_Record_Type_Definition then
                  if Node_Valid (VD.C1) and then Get_Node (VD.C1).Def_Kind = A_Record_Definition then
                     Collect_From_Comp_List (Get_Node (VD.C1).L1, Rec_Decl, False, Out_Comps);
                  end if;
               elsif VD.Type_Kind = A_Derived_Record_Extension_Definition then
                  if Node_Valid (VD.C2) and then Get_Node (VD.C2).Def_Kind = A_Record_Definition then
                     Collect_From_Comp_List (Get_Node (VD.C2).L1, Rec_Decl, False, Out_Comps);
                  end if;
               end if;
            elsif VD.Def_Kind = A_Protected_Definition then
               Collect_From_Comp_List (VD.L2, Rec_Decl, False, Out_Comps);
            end if;
         end;
      end if;
   end Collect_Own_Components;

   -- Collect all components root-to-derived (stopping at Stop_At if provided)
   procedure Collect_Record_Components
     (Ctx       : Context;
      Rec_Type  : Node_Id;
      Out_Comps : out Comp_Vecs.Vector;
      Stop_At   : Node_Id := Nil_Node_Id)
   is
      Chain    : Node_Vecs.Vector;
      Cur      : Node_Id := Unwrap_Record_Decl (Rec_Type);
      Stop_U   : constant Node_Id := Unwrap_Record_Decl (Stop_At);
      Depth    : Natural := 0;
   begin
      Out_Comps.Clear;
      while Node_Valid (Cur) and then Cur /= Stop_U and then Depth < 64 loop
         Chain.Append (Cur);
         Cur   := Get_Parent_Record_Type (Ctx, Cur);
         Depth := Depth + 1;
      end loop;

      -- Walk root-first so inherited components appear before extension components
      for I in reverse 1 .. Natural (Chain.Length) loop
         declare
            Rec_N : constant Node_Id := Chain.Element (I);
         begin
            Collect_Own_Components (Rec_N, Out_Comps, Inc_Disc => (I = Natural (Chain.Length)));
         end;
      end loop;
   end Collect_Record_Components;

   procedure Lookup_Field
     (Ctx      : in out Context;
      Rec_Type : Node_Id;
      Comp_Def : Node_Id;
      Found    : out Boolean;
      FE       : out Field_Entry)
   is
      procedure Try_Pair (T_N, C_N : Node_Id) is
         Key : Unsigned_64;
         Cur : Field_Maps.Cursor;
      begin
         if Found or else not Node_Valid (T_N) or else not Node_Valid (C_N) then
            return;
         end if;
         Key := Make_Pair_Key (T_N, C_N);
         Cur := Ctx.Fields.Find (Key);
         if Field_Maps.Has_Element (Cur) then
            FE    := Field_Maps.Element (Cur);
            Found := True;
         end if;
      end Try_Pair;

      procedure Try_For_Type (T_N : Node_Id) is
         Decl_C : Node_Id := Nil_Node_Id;
         Def_C  : Node_Id := Nil_Node_Id;
      begin
         if Found or else not Node_Valid (T_N) then
            return;
         end if;
         declare
            TI : constant Type_Info := Get_Type_Info (Ctx, T_N);
            pragma Unreferenced (TI);
         begin
            null;
         end;

         Try_Pair (T_N, Comp_Def);
         if not Found and then Node_Valid (Comp_Def) then
            if Get_Node (Comp_Def).Elem_Kind = A_Defining_Name then
               Decl_C := Decl_Of_Def_Name (Comp_Def);
               Try_Pair (T_N, Decl_C);
            elsif Get_Node (Comp_Def).Elem_Kind = A_Declaration then
               Def_C := First_Def_Name (Comp_Def);
               Try_Pair (T_N, Def_C);
            end if;
         end if;
      end Try_For_Type;

      Cur_T : Node_Id := Rec_Type;
      Depth : Natural := 0;
   begin
      Found := False;
      FE    := (others => <>);

      Try_For_Type (Rec_Type);
      if not Found then
         Try_For_Type (Full_Type_Decl (Rec_Type));
      end if;
      if not Found then
         Try_For_Type (Base_Type_Decl (Rec_Type));
      end if;
      if not Found then
         Try_For_Type (Unwrap_Record_Decl (Rec_Type));
      end if;

      -- Walk tagged ancestor chain (inherited components live at identical prefix offsets)
      Cur_T := Unwrap_Record_Decl (Rec_Type);
      while not Found and then Node_Valid (Cur_T) and then Depth < 64 loop
         Cur_T := Get_Parent_Record_Type (Ctx, Cur_T);
         if Node_Valid (Cur_T) then
            Try_For_Type (Cur_T);
         end if;
         Depth := Depth + 1;
      end loop;
   end Lookup_Field;

   function Emit_Field_Addr
     (Ctx      : in out Context;
      Base_Ptr : String;
      Offset   : Natural) return String
   is
   begin
      if Offset = 0 then
         return Base_Ptr;
      else
         declare
            R : constant String := Next_Reg (Ctx.E, "fld");
         begin
            Emit_Inst (Ctx.E, R & " = ptr_add.i64 " & Base_Ptr & ", " & Img (Offset));
            return R;
         end;
      end if;
   end Emit_Field_Addr;

   function Is_Sub_Byte_Bitfield (FE : Field_Entry; Comp_TI : Type_Info) return Boolean is
   begin
      if Comp_TI.Kind /= TK_Scalar or else not FE.Has_Explicit_Offset
        or else FE.Bit_Size = 0 or else FE.Bit_Size > 64
      then
         return False;
      end if;
      if FE.Bit_Offset /= 0 then
         return True;
      end if;
      if FE.Bit_Size not in 8 | 16 | 32 | 64 then
         return True;
      end if;
      -- Narrower than Comp_TI's scalar storage width (e.g., 16-bit Year_Number in i32)
      return Comp_TI.Byte_Size > 0 and then FE.Bit_Size < Comp_TI.Byte_Size * 8;
   end Is_Sub_Byte_Bitfield;

   function Bitfield_Needs_Sign_Extend
     (Ctx       : Context;
      Comp_Type : Node_Id;
      Comp_TI   : Type_Info) return Boolean
   is
   begin
      if Comp_TI.Is_Unsigned or else Comp_TI.Is_Float then
         return False;
      end if;
      if Ctx.Sem /= null and then Node_Valid (Comp_Type) and then Has_Sem (Comp_Type) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Comp_Type);
         begin
            if SI.Has_Static_Lo then
               if SI.Static_Lo.Kind = SV_Int and then A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val) then
                  return A95_Univ.To_I64 (SI.Static_Lo.Int_Val) < 0;
               elsif SI.Static_Lo.Kind = SV_Enum then
                  return False;
               end if;
            end if;
         end;
      end if;
      return True;
   end Bitfield_Needs_Sign_Extend;

   function Emit_Load_Bitfield
     (Ctx       : in out Context;
      F_Ptr     : String;
      FE        : Field_Entry;
      Comp_TI   : Type_Info;
      Comp_Type : Node_Id := Nil_Node_Id) return String
   is
      Eff_Bits : constant Natural     := (if FE.Bit_Size >= 64 then 64 elsif FE.Bit_Size = 0 then 1 else FE.Bit_Size);
      Mask     : constant Unsigned_64 :=
        (if Eff_Bits >= 64 then Unsigned_64'Last else Shift_Left (Unsigned_64 (1), Eff_Bits) - 1);
      Mask_I64 : constant Integer_64  :=
        (if Eff_Bits >= 64 then -1 else Integer_64 (Mask));
      Msk_R    : constant String      := Emit_Int_Const (Ctx, Mask_I64, "i64", "bfm");
      Eff_Span : constant Natural     :=
        Natural'Max (FE.Field_Size, (FE.Bit_Offset + Eff_Bits + 7) / 8);
      Val64    : Unbounded_String;
      Out_R    : Unbounded_String;
   begin
      -- Load storage unit safely at byte alignment 1 (handles cross-byte spans up to 9 bytes!)
      if Eff_Span > 8 and then FE.Bit_Offset > 0 then
         declare
            Lo64 : constant String := Next_Reg (Ctx.E, "bfl64");
            Hi_P : constant String := Emit_Field_Addr (Ctx, F_Ptr, 8);
            Hi_B : constant String := Next_Reg (Ctx.E, "bfhb");
            Hi64 : constant String := Next_Reg (Ctx.E, "bfh64");
            Sh_L : constant String := Next_Reg (Ctx.E, "bfsl");
            Sh_H : constant String := Next_Reg (Ctx.E, "bfsh");
            Comb : constant String := Next_Reg (Ctx.E, "bfcb");
            V_M  : constant String := Next_Reg (Ctx.E, "bfv");
         begin
            Emit_Inst (Ctx.E, Lo64 & " = load.i64 " & F_Ptr & ", align 1");
            Emit_Inst (Ctx.E, Hi_B & " = load.i8 " & Hi_P & ", align 1");
            Emit_Inst (Ctx.E, Hi64 & " = zext.i64 " & Hi_B);
            Emit_Inst (Ctx.E, Sh_L & " = shr.i64 " & Lo64 & ", " & Img (FE.Bit_Offset));
            Emit_Inst (Ctx.E, Sh_H & " = shl.i64 " & Hi64 & ", " & Img (64 - FE.Bit_Offset));
            Emit_Inst (Ctx.E, Comb & " = or.i64 " & Sh_L & ", " & Sh_H);
            if Eff_Bits < 64 then
               Emit_Inst (Ctx.E, V_M & " = and.i64 " & Comb & ", " & Msk_R);
               Val64 := To_Unbounded_String (V_M);
            else
               Val64 := To_Unbounded_String (Comb);
            end if;
         end;
      else
         declare
            Raw64 : constant String := Next_Reg (Ctx.E, "bfr");
            Sh    : constant String := Next_Reg (Ctx.E, "bfsh");
            V_M   : constant String := Next_Reg (Ctx.E, "bfv");
         begin
            if Eff_Span <= 1 then
               declare
                  B : constant String := Next_Reg (Ctx.E, "bfb");
               begin
                  Emit_Inst (Ctx.E, B & " = load.i8 " & F_Ptr & ", align 1");
                  Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & B);
               end;
            elsif Eff_Span <= 2 then
               declare
                  H : constant String := Next_Reg (Ctx.E, "bfh");
               begin
                  Emit_Inst (Ctx.E, H & " = load.i16 " & F_Ptr & ", align 1");
                  Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & H);
               end;
            elsif Eff_Span <= 4 then
               declare
                  W : constant String := Next_Reg (Ctx.E, "bfw");
               begin
                  Emit_Inst (Ctx.E, W & " = load.i32 " & F_Ptr & ", align 1");
                  Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & W);
               end;
            else
               Emit_Inst (Ctx.E, Raw64 & " = load.i64 " & F_Ptr & ", align 1");
            end if;

            if FE.Bit_Offset > 0 then
               Emit_Inst (Ctx.E, Sh & " = shr.i64 " & Raw64 & ", " & Img (FE.Bit_Offset));
            else
               Emit_Inst (Ctx.E, Sh & " = add.i64 " & Raw64 & ", 0");
            end if;
            if Eff_Bits < 64 then
               Emit_Inst (Ctx.E, V_M & " = and.i64 " & Sh & ", " & Msk_R);
               Val64 := To_Unbounded_String (V_M);
            else
               Val64 := To_Unbounded_String (Sh);
            end if;
         end;
      end if;

      if Comp_TI.Is_Float then
         declare
            PT : constant String := To_String (Comp_TI.Pir_Type);
            BC : constant String := Next_Reg (Ctx.E, "bff");
         begin
            if PT = "f32" then
               declare
                  I32 : constant String := Next_Reg (Ctx.E, "bfi32");
               begin
                  Emit_Inst (Ctx.E, I32 & " = trunc.i32 " & To_String (Val64));
                  Emit_Inst (Ctx.E, BC & " = bitcast.f32 " & I32);
               end;
            else
               Emit_Inst (Ctx.E, BC & " = bitcast.f64 " & To_String (Val64));
            end if;
            return BC;
         end;
      end if;

      if Eff_Bits < 64 and then Bitfield_Needs_Sign_Extend (Ctx, Comp_Type, Comp_TI) then
         declare
            S_Amt : constant Natural := 64 - Eff_Bits;
            Sl    : constant String  := Next_Reg (Ctx.E, "bfsl");
            Sr    : constant String  := Next_Reg (Ctx.E, "bfsr");
         begin
            Emit_Inst (Ctx.E, Sl & " = shl.i64 " & To_String (Val64) & ", " & Img (S_Amt));
            Emit_Inst (Ctx.E, Sr & " = sar.i64 " & Sl & ", " & Img (S_Amt));
            Out_R := To_Unbounded_String (Sr);
         end;
      else
         Out_R := Val64;
      end if;

      return Emit_Int_Convert (Ctx, To_String (Out_R), "i64", To_String (Comp_TI.Pir_Type), Comp_TI.Is_Unsigned);
   end Emit_Load_Bitfield;

   procedure Emit_Store_Bitfield
     (Ctx        : in out Context;
      Base_Ptr   : String;
      Val_Reg    : String;
      Val_Pir    : String;
      Span_Bytes : Natural;
      Bit_Off    : Natural;
      Bit_Size   : Natural)
   is
      V64_U    : Unbounded_String;
      Eff_Bits : constant Natural     := (if Bit_Size >= 64 then 64 elsif Bit_Size = 0 then 1 else Bit_Size);
      Mask     : constant Unsigned_64 :=
        (if Eff_Bits >= 64 then Unsigned_64'Last else Shift_Left (Unsigned_64 (1), Eff_Bits) - 1);
      Mask_I64 : constant Integer_64  :=
        (if Eff_Bits >= 64 then -1 else Integer_64 (Mask));
      Msk_R    : constant String      := Emit_Int_Const (Ctx, Mask_I64, "i64", "bfm");
      Eff_Span : constant Natural     := Natural'Max (Span_Bytes, (Bit_Off + Eff_Bits + 7) / 8);
      Cl_V     : constant String      := Next_Reg (Ctx.E, "bfcv");
      Sh_V     : constant String      := Next_Reg (Ctx.E, "bfsv");
      Sh_M     : constant String      := Next_Reg (Ctx.E, "bfsm");
      Inv_M    : constant String      := Next_Reg (Ctx.E, "bfim");
      Old64    : constant String      := Next_Reg (Ctx.E, "bfo");
      Clr      : constant String      := Next_Reg (Ctx.E, "bfcl");
      New64    : constant String      := Next_Reg (Ctx.E, "bfn");
   begin
      if Val_Pir = "f32" then
         declare
            BI32 : constant String := Next_Reg (Ctx.E, "bfb32");
            BI64 : constant String := Next_Reg (Ctx.E, "bfb64");
         begin
            Emit_Inst (Ctx.E, BI32 & " = bitcast.i32 " & Val_Reg);
            Emit_Inst (Ctx.E, BI64 & " = zext.i64 " & BI32);
            V64_U := To_Unbounded_String (BI64);
         end;
      elsif Val_Pir = "f64" then
         declare
            BI64 : constant String := Next_Reg (Ctx.E, "bfb64");
         begin
            Emit_Inst (Ctx.E, BI64 & " = bitcast.i64 " & Val_Reg);
            V64_U := To_Unbounded_String (BI64);
         end;
      else
         V64_U := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Val_Reg, Val_Pir, True));
      end if;

      Emit_Inst (Ctx.E, Cl_V & " = and.i64 " & To_String (V64_U) & ", " & Msk_R);
      if Bit_Off > 0 then
         Emit_Inst (Ctx.E, Sh_V & " = shl.i64 " & Cl_V & ", " & Img (Bit_Off));
         Emit_Inst (Ctx.E, Sh_M & " = shl.i64 " & Msk_R & ", " & Img (Bit_Off));
      else
         Emit_Inst (Ctx.E, Sh_V & " = add.i64 " & Cl_V & ", 0");
         Emit_Inst (Ctx.E, Sh_M & " = add.i64 " & Msk_R & ", 0");
      end if;
      Emit_Inst (Ctx.E, Inv_M & " = not.i64 " & Sh_M);

      if Eff_Span > 8 and then Bit_Off > 0 then
         -- 9-byte span (e.g. 64-bit bitfield at non-zero bit offset): update low 8 bytes + high byte
         Emit_Inst (Ctx.E, Old64 & " = load.i64 " & Base_Ptr & ", align 1");
         Emit_Inst (Ctx.E, Clr & " = and.i64 " & Old64 & ", " & Inv_M);
         Emit_Inst (Ctx.E, New64 & " = or.i64 " & Clr & ", " & Sh_V);
         Emit_Inst (Ctx.E, "store.i64 " & New64 & ", " & Base_Ptr & ", align 1");
         declare
            Hi_P   : constant String := Emit_Field_Addr (Ctx, Base_Ptr, 8);
            Hi_B   : constant String := Next_Reg (Ctx.E, "bfhb");
            Hi_O64 : constant String := Next_Reg (Ctx.E, "bfho");
            Hi_V   : constant String := Next_Reg (Ctx.E, "bfhv");
            Hi_M   : constant String := Next_Reg (Ctx.E, "bfhm");
            Hi_Inv : constant String := Next_Reg (Ctx.E, "bfhi");
            Hi_Clr : constant String := Next_Reg (Ctx.E, "bfhc");
            Hi_N64 : constant String := Next_Reg (Ctx.E, "bfhn");
            Hi_NB  : constant String := Next_Reg (Ctx.E, "bfhnb");
         begin
            Emit_Inst (Ctx.E, Hi_B & " = load.i8 " & Hi_P & ", align 1");
            Emit_Inst (Ctx.E, Hi_O64 & " = zext.i64 " & Hi_B);
            Emit_Inst (Ctx.E, Hi_V & " = shr.i64 " & Cl_V & ", " & Img (64 - Bit_Off));
            Emit_Inst (Ctx.E, Hi_M & " = shr.i64 " & Msk_R & ", " & Img (64 - Bit_Off));
            Emit_Inst (Ctx.E, Hi_Inv & " = not.i64 " & Hi_M);
            Emit_Inst (Ctx.E, Hi_Clr & " = and.i64 " & Hi_O64 & ", " & Hi_Inv);
            Emit_Inst (Ctx.E, Hi_N64 & " = or.i64 " & Hi_Clr & ", " & Hi_V);
            Emit_Inst (Ctx.E, Hi_NB & " = trunc.i8 " & Hi_N64);
            Emit_Inst (Ctx.E, "store.i8 " & Hi_NB & ", " & Hi_P & ", align 1");
         end;
      elsif Eff_Span <= 1 then
         declare
            B  : constant String := Next_Reg (Ctx.E, "bfb");
            NB : constant String := Next_Reg (Ctx.E, "bfnb");
         begin
            Emit_Inst (Ctx.E, B & " = load.i8 " & Base_Ptr & ", align 1");
            Emit_Inst (Ctx.E, Old64 & " = zext.i64 " & B);
            Emit_Inst (Ctx.E, Clr & " = and.i64 " & Old64 & ", " & Inv_M);
            Emit_Inst (Ctx.E, New64 & " = or.i64 " & Clr & ", " & Sh_V);
            Emit_Inst (Ctx.E, NB & " = trunc.i8 " & New64);
            Emit_Inst (Ctx.E, "store.i8 " & NB & ", " & Base_Ptr & ", align 1");
         end;
      elsif Eff_Span <= 2 then
         declare
            H  : constant String := Next_Reg (Ctx.E, "bfh");
            NH : constant String := Next_Reg (Ctx.E, "bfnh");
         begin
            Emit_Inst (Ctx.E, H & " = load.i16 " & Base_Ptr & ", align 1");
            Emit_Inst (Ctx.E, Old64 & " = zext.i64 " & H);
            Emit_Inst (Ctx.E, Clr & " = and.i64 " & Old64 & ", " & Inv_M);
            Emit_Inst (Ctx.E, New64 & " = or.i64 " & Clr & ", " & Sh_V);
            Emit_Inst (Ctx.E, NH & " = trunc.i16 " & New64);
            Emit_Inst (Ctx.E, "store.i16 " & NH & ", " & Base_Ptr & ", align 1");
         end;
      elsif Eff_Span <= 4 then
         declare
            W  : constant String := Next_Reg (Ctx.E, "bfw");
            NW : constant String := Next_Reg (Ctx.E, "bfnw");
         begin
            Emit_Inst (Ctx.E, W & " = load.i32 " & Base_Ptr & ", align 1");
            Emit_Inst (Ctx.E, Old64 & " = zext.i64 " & W);
            Emit_Inst (Ctx.E, Clr & " = and.i64 " & Old64 & ", " & Inv_M);
            Emit_Inst (Ctx.E, New64 & " = or.i64 " & Clr & ", " & Sh_V);
            Emit_Inst (Ctx.E, NW & " = trunc.i32 " & New64);
            Emit_Inst (Ctx.E, "store.i32 " & NW & ", " & Base_Ptr & ", align 1");
         end;
      else
         Emit_Inst (Ctx.E, Old64 & " = load.i64 " & Base_Ptr & ", align 1");
         Emit_Inst (Ctx.E, Clr & " = and.i64 " & Old64 & ", " & Inv_M);
         Emit_Inst (Ctx.E, New64 & " = or.i64 " & Clr & ", " & Sh_V);
         Emit_Inst (Ctx.E, "store.i64 " & New64 & ", " & Base_Ptr & ", align 1");
      end if;
   end Emit_Store_Bitfield;

   function Emit_Load_Scalar_Field
     (Ctx       : in out Context;
      F_Ptr     : String;
      FE        : Field_Entry;
      Comp_TI   : Type_Info;
      Comp_Type : Node_Id) return String
   is
   begin
      if Is_Sub_Byte_Bitfield (FE, Comp_TI) then
         return Emit_Load_Bitfield (Ctx, F_Ptr, FE, Comp_TI, Comp_Type);
      else
         declare
            Store_Pir : constant String   := Elem_Storage_Pir_Type (Ctx, Comp_TI);
            Al        : constant Positive :=
              (if FE.Has_Explicit_Offset then 1 else Safe_Align (Elem_Storage_Align (Comp_TI)));
            Raw_R     : constant String   := Next_Reg (Ctx.E, "fval");
         begin
            Emit_Inst (Ctx.E, Raw_R & " = load." & Store_Pir & " " & F_Ptr & ", align " & Img (Al));
            if Store_Pir /= To_String (Comp_TI.Pir_Type) then
               return Emit_Int_Convert (Ctx, Raw_R, Store_Pir, To_String (Comp_TI.Pir_Type), Comp_TI.Is_Unsigned);
            else
               return Raw_R;
            end if;
         end;
      end if;
   end Emit_Load_Scalar_Field;

   procedure Emit_Store_Scalar_Field
     (Ctx     : in out Context;
      F_Ptr   : String;
      FE      : Field_Entry;
      Val_Reg : String;
      Comp_TI : Type_Info)
   is
   begin
      if Is_Sub_Byte_Bitfield (FE, Comp_TI) then
         Emit_Store_Bitfield
           (Ctx        => Ctx,
            Base_Ptr   => F_Ptr,
            Val_Reg    => Val_Reg,
            Val_Pir    => To_String (Comp_TI.Pir_Type),
            Span_Bytes => FE.Field_Size,
            Bit_Off    => FE.Bit_Offset,
            Bit_Size   => FE.Bit_Size);
      else
         declare
            Store_Pir : constant String   := Elem_Storage_Pir_Type (Ctx, Comp_TI);
            Al        : constant Positive :=
              (if FE.Has_Explicit_Offset then 1 else Safe_Align (Elem_Storage_Align (Comp_TI)));
            Final_R   : Unbounded_String  := To_Unbounded_String (Val_Reg);
         begin
            if Store_Pir /= To_String (Comp_TI.Pir_Type) then
               Final_R := To_Unbounded_String
                 (Emit_Int_Convert (Ctx, Val_Reg, To_String (Comp_TI.Pir_Type), Store_Pir, Comp_TI.Is_Unsigned));
            end if;
            Emit_Inst (Ctx.E, "store." & Store_Pir & " " & To_String (Final_R) & ", " & F_Ptr & ", align " & Img (Al));
         end;
      end if;
   end Emit_Store_Scalar_Field;

   function Eval_Variant_Choices_Match
     (Ctx      : in out Context;
      Var_Node : Node_Id;
      D_Val64  : String;
      D_Type   : Node_Id;
      Has_Oth  : out Boolean) return String
   is
      VR      : constant Node_Rec := Get_Node (Var_Node);
      Match_R : Unbounded_String  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "vcm"));
      D_Uns   : constant Boolean  := Get_Type_Info (Ctx, D_Type).Is_Unsigned;
   begin
      Has_Oth := False;
      for K in 1 .. List_Length (VR.L1) loop
         declare
            Ch  : constant Node_Id  := List_Item (VR.L1, K);
            ChR : constant Node_Rec := Get_Node (Ch);
         begin
            if ChR.Def_Kind = An_Others_Choice then
               Has_Oth := True;
            elsif ChR.Elem_Kind = A_Definition then
               declare
                  Pir_T, Lo_R, Hi_R : Unbounded_String;
                  Lo64, Hi64 : Unbounded_String;
                  Ge_R : constant String := Next_Reg (Ctx.E, "vcge");
                  Le_R : constant String := Next_Reg (Ctx.E, "vcle");
                  In_R : constant String := Next_Reg (Ctx.E, "vcin");
                  NM   : constant String := Next_Reg (Ctx.E, "vcm");
               begin
                  Emit_Discrete_Range (Ctx, Ch, Pir_T, Lo_R, Hi_R);
                  Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), D_Uns));
                  Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), D_Uns));
                  Emit_Inst (Ctx.E, Ge_R & " = cmp_ge_s.i64 " & D_Val64 & ", " & To_String (Lo64));
                  Emit_Inst (Ctx.E, Le_R & " = cmp_le_s.i64 " & D_Val64 & ", " & To_String (Hi64));
                  Emit_Inst (Ctx.E, In_R & " = and.i8 " & Ge_R & ", " & Le_R);
                  Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & In_R);
                  Match_R := To_Unbounded_String (NM);
               end;
            else
               declare
                  CV  : constant Expr_Val := Emit_Expr (Ctx, Ch, D_Type);
                  C64 : constant String   :=
                    Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), D_Uns);
                  Eq  : constant String   := Next_Reg (Ctx.E, "vceq");
                  NM  : constant String   := Next_Reg (Ctx.E, "vcm");
               begin
                  Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & D_Val64 & ", " & C64);
                  Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & Eq);
                  Match_R := To_Unbounded_String (NM);
               end;
            end if;
         end;
      end loop;
      return To_String (Match_R);
   end Eval_Variant_Choices_Match;

   function Component_Subtype_Indication (Comp : Comp_Entry) return Node_Id is
   begin
      if Node_Valid (Comp.Decl_Node) then
         declare
            CR : constant Node_Rec := Get_Node (Comp.Decl_Node);
         begin
            if Node_Valid (CR.C1) then
               declare
                  C1R : constant Node_Rec := Get_Node (CR.C1);
                  Sub : Node_Id           := CR.C1;
               begin
                  if C1R.Def_Kind = A_Component_Definition and then Node_Valid (C1R.C1) then
                     Sub := C1R.C1;
                  end if;
                  if Node_Valid (Sub) and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Sub).C2)
                  then
                     return Sub;
                  end if;
               end;
            end if;
         end;
      end if;
      return Nil_Node_Id;
   end Component_Subtype_Indication;

   -- RM 3.7.2(3), 4.3.1(17): Check compatibility of a discriminant-dependent
   -- constrained access component subtype (e.g. `AP : Small_Arr_Ptr (1 .. N)`,
   -- `IP : Inner_Ptr (M => N)`) against the designated type's index/discriminant
   -- subtype even when the component value is null!
   -- Caller must have the enclosing record's discriminants bound in Ctx.Vars.
   procedure Emit_Check_Access_Comp_Compat
     (Ctx  : in out Context;
      Comp : Comp_Entry)
   is
      Comp_Sub : Node_Id;
      Constr   : Node_Id;
      CK       : Asis.Constraint_Kinds;
      Des_T    : Node_Id;
   begin
      if not Ctx.Enable_Checks or else Is_Terminated (Ctx.E)
        or else not Node_Valid (Comp.Comp_Type)
        or else not Is_Access (Comp.Comp_Type)
      then
         return;
      end if;
      Comp_Sub := Component_Subtype_Indication (Comp);
      if not Node_Valid (Comp_Sub) then
         return;
      end if;
      Constr := Get_Node (Comp_Sub).C2;
      if not Node_Valid (Constr) then
         return;
      end if;
      CK    := Get_Node (Constr).Constraint_Kind;
      Des_T := Designated_Type (Comp.Comp_Type);
      if not Node_Valid (Des_T) then
         return;
      end if;

      if CK = An_Index_Constraint then
         declare
            CR : constant Node_Rec := Get_Node (Constr);
            ND : constant Natural  := Natural'Min (Max_Array_Dims, List_Length (CR.L1));
         begin
            for D in 1 .. ND loop
               declare
                  Rng_N : constant Node_Id := List_Item (CR.L1, D);
               begin
                  if not Ctx.Vars.Contains (Rng_N) then
                     declare
                        Idx_T : constant Node_Id := Array_Index_Type (Des_T, D);
                        Is_U  : constant Boolean :=
                          (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                           and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
                        RPir, RLo, RHi : Unbounded_String;
                     begin
                        Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                        if Node_Valid (Idx_T) and then Length (RLo) > 0 and then Length (RHi) > 0 then
                           declare
                              L64      : constant String := Emit_Widen_To_I64 (Ctx, To_String (RLo), To_String (RPir), Is_U);
                              H64      : constant String := Emit_Widen_To_I64 (Ctx, To_String (RHi), To_String (RPir), Is_U);
                              Non_Null : constant String := Next_Reg (Ctx.E, "acnn");
                              Chk_L    : constant String := Next_Label (Ctx.E, "acc_ck");
                              Dn_L     : constant String := Next_Label (Ctx.E, "acc_ok");
                           begin
                              if Is_U then
                                 Emit_Inst (Ctx.E, Non_Null & " = cmp_le_u.i64 " & L64 & ", " & H64);
                              else
                                 Emit_Inst (Ctx.E, Non_Null & " = cmp_le_s.i64 " & L64 & ", " & H64);
                              end if;
                              Emit_Term (Ctx.E, "br " & Non_Null & ", " & Chk_L & ", " & Dn_L);
                              Emit_Label (Ctx.E, Chk_L);
                              Emit_Range_Check (Ctx, To_String (RLo), To_String (RPir), Idx_T);
                              Emit_Range_Check (Ctx, To_String (RHi), To_String (RPir), Idx_T);
                              Emit_Term (Ctx.E, "jmp " & Dn_L);
                              Emit_Label (Ctx.E, Dn_L);
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      elsif CK = A_Discriminant_Constraint then
         declare
            CR     : constant Node_Rec := Get_Node (Constr);
            Comps  : Comp_Vecs.Vector;
            DComps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Des_T, Comps);
            for C of Comps loop
               if C.Is_Disc then
                  DComps.Append (C);
               end if;
            end loop;

            for K in 1 .. List_Length (CR.L1) loop
               declare
                  Assoc_N : constant Node_Id := List_Item (CR.L1, K);
               begin
                  if not Ctx.Vars.Contains (Assoc_N) then
                     declare
                        AR     : constant Node_Rec := Get_Node (Assoc_N);
                        Expr_N : constant Node_Id  :=
                          (if AR.Elem_Kind = An_Association then AR.C2 else Assoc_N);
                        D_Idx  : Natural := 0;
                     begin
                        if AR.Elem_Kind = An_Association
                          and then (List_Length (AR.L1) >= 1 or else Node_Valid (AR.C1))
                        then
                           declare
                              Sel_N : constant Node_Id :=
                                (if List_Length (AR.L1) >= 1 then List_Item (AR.L1, 1) else AR.C1);
                              Want  : constant String := To_Lower (Name_Text (Get_Node (Sel_N).Name));
                           begin
                              for DI in 1 .. Natural (DComps.Length) loop
                                 if Node_Valid (DComps.Element (DI).Def_Node)
                                   and then To_Lower (Name_Text (Get_Node (DComps.Element (DI).Def_Node).Name)) = Want
                                 then
                                    D_Idx := DI;
                                    exit;
                                 end if;
                              end loop;
                           end;
                        elsif K <= Natural (DComps.Length) then
                           D_Idx := K;
                        end if;

                        if D_Idx > 0 then
                           declare
                              D_Type : constant Node_Id   := DComps.Element (D_Idx).Comp_Type;
                              DTI    : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                              EV     : constant Expr_Val  := Emit_Expr (Ctx, Expr_N, D_Type);
                              Unused : constant String    := Emit_Typed_Scalar_Convert
                                (Ctx         => Ctx,
                                 Val_Reg     => To_String (EV.Reg),
                                 Src_Type    => EV.Ada_Type,
                                 Src_Pir     => To_String (EV.Pir_Type),
                                 Dst_Type    => D_Type,
                                 Dst_Pir     => To_String (DTI.Pir_Type),
                                 Check_Range => True);
                              pragma Unreferenced (Unused);
                           begin
                              null;
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
      end if;
   end Emit_Check_Access_Comp_Compat;

   procedure Store_Expr_Into_Component
     (Ctx       : in out Context;
      Rec_Ptr   : String;
      Rec_Type  : Node_Id;
      Comp      : Comp_Entry;
      Val_Expr  : Node_Id)
   is
      Found         : Boolean;
      FE            : Field_Entry;
      Comp_Sub      : constant Node_Id   := Component_Subtype_Indication (Comp);
      Has_Inline_IC : constant Boolean   :=
        Node_Valid (Comp_Sub)
        and then Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = An_Index_Constraint;
      Expr_Tgt      : constant Node_Id   := (if Has_Inline_IC then Comp_Sub else Comp.Comp_Type);
      Comp_TI       : constant Type_Info := Get_Type_Info (Ctx, Comp.Comp_Type);
      Val           : Expr_Val;
   begin
      if Has_Inline_IC and then not Comp.Is_Disc then
         declare
            All_C  : Comp_Vecs.Vector;
            Added  : Node_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Rec_Type, All_C);
            for C of All_C loop
               if C.Is_Disc and then Node_Valid (C.Def_Node) and then not Ctx.Vars.Contains (C.Def_Node) then
                  declare
                     DF  : Boolean;
                     DFE : Field_Entry;
                  begin
                     Lookup_Field (Ctx, Rec_Type, C.Def_Node, DF, DFE);
                     if DF then
                        declare
                           DTI  : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                           DP   : constant String    := Emit_Field_Addr (Ctx, Rec_Ptr, DFE.Byte_Offset);
                           ValR : constant String    := Emit_Load_Scalar_Field (Ctx, DP, DFE, DTI, C.Comp_Type);
                           VI   : Var_Info;
                        begin
                           VI.Kind     := VK_Param_Val;
                           VI.Pir_Name := To_Unbounded_String (ValR);
                           VI.Pir_Type := DTI.Pir_Type;
                           VI.Ada_Type := C.Comp_Type;
                           VI.Align    := Safe_Align (DTI.Align);
                           Ctx.Vars.Include (C.Def_Node, VI);
                           Added.Append (C.Def_Node);
                        end;
                     end if;
                  end;
               end if;
            end loop;
            Val := Emit_Expr (Ctx, Val_Expr, Expr_Tgt);
            for K of Added loop
               Ctx.Vars.Exclude (K);
            end loop;
         end;
      else
         Val := Emit_Expr (Ctx, Val_Expr, Expr_Tgt);
      end if;
      Lookup_Field (Ctx, Rec_Type, Comp.Def_Node, Found, FE);
      declare
         F_Ptr : constant String := Emit_Field_Addr (Ctx, Rec_Ptr, FE.Byte_Offset);
      begin
         if Comp_TI.Kind = TK_Scalar then
            declare
               Conv_R : constant String :=
                 Emit_Typed_Scalar_Convert
                   (Ctx         => Ctx,
                    Val_Reg     => To_String (Val.Reg),
                    Src_Type    => Val.Ada_Type,
                    Src_Pir     => To_String (Val.Pir_Type),
                    Dst_Type    => Comp.Comp_Type,
                    Dst_Pir     => To_String (Comp_TI.Pir_Type),
                    Check_Range => Ctx.Enable_Checks);
            begin
               if Found then
                  Emit_Store_Scalar_Field (Ctx, F_Ptr, FE, Conv_R, Comp_TI);
               else
                  Emit_Store_Scalar_Field (Ctx, F_Ptr, (others => <>), Conv_R, Comp_TI);
               end if;
            end;
         elsif Comp_TI.Kind = TK_Unconstrained_Array
           or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
         then
            -- Discriminant-dependent / dynamic array component stored as inline @AdaArrDesc
            declare
               ND       : constant Positive :=
                 (if Comp_TI.NDims > 0 then Comp_TI.NDims
                  elsif Val.NDims > 0 then Val.NDims
                  else 1);
               Elem_T   : constant Node_Id   := Array_Component_Type (Comp.Comp_Type);
               Elem_TI  : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
               Elem_Sz  : constant Natural   := Elem_Storage_Size (Elem_TI);
               Elem_Al  : constant Positive  := Safe_Align (Elem_Storage_Align (Elem_TI));
               Firsts   : Str_Array;
               Lasts    : Str_Array;
               Tot_E    : Unbounded_String;
               Tot_B    : Unbounded_String;
               Alloc_Sz : constant String    := Next_Reg (Ctx.E, "dasz");
               Data_Ptr : Unbounded_String;
            begin
               for D in 1 .. ND loop
                  A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Val, D, Firsts (D), Lasts (D));
               end loop;
               A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
               Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
               Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", " & Img (Elem_Al), "ptr", Data_Ptr);
               Emit_Guarded_Memmove (Ctx, To_String (Data_Ptr), To_String (Val.Reg), To_String (Tot_B), Elem_Al);
               A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, F_Ptr, To_String (Data_Ptr), Firsts, Lasts, ND);
            end;
         else
            Emit_Copy_Composite (Ctx, F_Ptr, Val, Comp.Comp_Type, Is_Assign => False, Register_Fin => False);
         end if;
      end;
   end Store_Expr_Into_Component;

   procedure Emit_Store_Tag
     (Ctx       : in out Context;
      Obj_Ptr   : String;
      Type_Decl : Node_Id)
   is
      Spec_T  : constant Node_Id := Unwrap_Record_Decl (Type_Decl);
      Tag_Sym : constant String  := Ensure_Tag_Descriptor (Ctx, Spec_T);
      Tag_R   : constant String  := Next_Reg (Ctx.E, "tag");
   begin
      Emit_Inst (Ctx.E, Tag_R & " = addr " & Tag_Sym);
      Emit_Inst (Ctx.E, "store.ptr " & Tag_R & ", " & Obj_Ptr & ", align 8");
   end Emit_Store_Tag;

   procedure Emit_Guarded_Memmove
     (Ctx     : in out Context;
      Dst_Ptr : String;
      Src_Ptr : String;
      Bytes   : String;
      Align   : Positive)
   is
      Pos_C  : constant String := Next_Reg (Ctx.E, "mmpos");
      Do_Lbl : constant String := Next_Label (Ctx.E, "mm_do");
      En_Lbl : constant String := Next_Label (Ctx.E, "mm_end");
   begin
      Emit_Inst (Ctx.E, Pos_C & " = cmp_gt_s.i64 " & Bytes & ", 0");
      Emit_Term (Ctx.E, "br " & Pos_C & ", " & Do_Lbl & ", " & En_Lbl);
      Emit_Label (Ctx.E, Do_Lbl);
      Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_Ptr & ", " & Bytes & ", align " & Img (Align));
      Emit_Term (Ctx.E, "jmp " & En_Lbl);
      Emit_Label (Ctx.E, En_Lbl);
   end Emit_Guarded_Memmove;

   procedure Emit_Guarded_Memset_Zero
     (Ctx     : in out Context;
      Dst_Ptr : String;
      Bytes   : String;
      Align   : Positive)
   is
      Pos_C  : constant String := Next_Reg (Ctx.E, "mzpos");
      Do_Lbl : constant String := Next_Label (Ctx.E, "mz_do");
      En_Lbl : constant String := Next_Label (Ctx.E, "mz_end");
   begin
      Emit_Inst (Ctx.E, Pos_C & " = cmp_gt_s.i64 " & Bytes & ", 0");
      Emit_Term (Ctx.E, "br " & Pos_C & ", " & Do_Lbl & ", " & En_Lbl);
      Emit_Label (Ctx.E, Do_Lbl);
      Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, " & Bytes & ", align " & Img (Align));
      Emit_Term (Ctx.E, "jmp " & En_Lbl);
      Emit_Label (Ctx.E, En_Lbl);
   end Emit_Guarded_Memset_Zero;

   -- =========================================================================
   -- Controlled Type Primitive Discovery & Dispatch Helpers
   -- =========================================================================

   function Is_Base_Finalization_Noop (Prim_Decl : Node_Id) return Boolean is
      PR : constant Node_Rec := Get_Node (Prim_Decl);
   begin
      if not Node_Valid (Prim_Decl) then
         return True;
      end if;
      if PR.Is_Abstract then
         return True;
      end if;
      if Unit_Valid (PR.Unit) then
         declare
            UName : constant String := To_Lower (To_String (Get_Unit (PR.Unit).Full_Name));
         begin
            if UName = "ada.finalization" then
               return True;
            end if;
         end;
      end if;
      return False;
   end Is_Base_Finalization_Noop;

   procedure Find_Controlled_Prim
     (Ctx       : Context;
      Obj_Type  : Node_Id;
      Prim_Name : String;
      Prim_Decl : out Node_Id;
      Slot_Idx  : out Integer)
   is
      Spec_T : constant Node_Id := Unwrap_Record_Decl (Obj_Type);
      Target : constant String  := To_Lower (Prim_Name);
   begin
      Prim_Decl := Nil_Node_Id;
      Slot_Idx  := -1;
      if not Node_Valid (Spec_T) or else not Has_Sem (Spec_T) then
         return;
      end if;
      declare
         SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Spec_T);
      begin
         for I in 1 .. Natural (SI.Primitives.Length) loop
            declare
               P_Node : constant Node_Id := SI.Primitives.Element (I);
               DN     : constant Node_Id :=
                 (if Get_Node (P_Node).Elem_Kind = A_Defining_Name then P_Node
                  else First_Def_Name (P_Node));
               PD     : constant Node_Id :=
                 (if Get_Node (P_Node).Elem_Kind = A_Declaration then P_Node
                  else Decl_Of_Def_Name (P_Node));
            begin
               if Node_Valid (DN) and then To_Lower (Name_Text (Get_Node (DN).Name)) = Target then
                  Prim_Decl := PD;
                  Slot_Idx  := I - 1;
                  return;
               end if;
            end;
         end loop;
      end;
   end Find_Controlled_Prim;

   procedure Emit_Controlled_Call
     (Ctx       : in out Context;
      Obj_Ptr   : String;
      Obj_Type  : Node_Id;
      Prim_Name : String)
   is
      Prim_Decl : Node_Id;
      Slot_Idx  : Integer;
      Dummy     : Unbounded_String;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      if not Is_Controlled_Type (Ctx.Sem.all, Obj_Type) and then not Get_Type_Info (Ctx, Obj_Type).Is_Controlled then
         return;
      end if;

      Find_Controlled_Prim (Ctx, Obj_Type, Prim_Name, Prim_Decl, Slot_Idx);

      -- Class-wide dispatch via vtable at runtime
      if Is_Class_Wide (Obj_Type) and then Slot_Idx >= 0 then
         declare
            Tag_R    : constant String := Next_Reg (Ctx.E, "ctag");
            Vt_R     : Unbounded_String;
            Vt_Ok    : constant String := Next_Reg (Ctx.E, "cvtok");
            Slot_P   : constant String := Next_Reg (Ctx.E, "cslp");
            Fn_P     : constant String := Next_Reg (Ctx.E, "cfnp");
            Fn_Ok    : constant String := Next_Reg (Ctx.E, "cfnok");
            L_Load   : constant String := Next_Label (Ctx.E, "ctrl_ld");
            L_Call   : constant String := Next_Label (Ctx.E, "ctrl_cl");
            L_Done   : constant String := Next_Label (Ctx.E, "ctrl_dn");
         begin
            Add_Sig_Decl (Ctx.E, "@__ada_ctrl_sig", "sig @__ada_ctrl_sig = (ptr) -> void cc ""c""");
            Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & Obj_Ptr & ", align 8");
            Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", Tag_R, "ptr", Vt_R, Nounwind => True);
            Emit_Inst (Ctx.E, Vt_Ok & " = cmp_ne.ptr " & To_String (Vt_R) & ", 0");
            Emit_Term (Ctx.E, "br " & Vt_Ok & ", " & L_Load & ", " & L_Done);

            Emit_Label (Ctx.E, L_Load);
            Emit_Inst (Ctx.E, Slot_P & " = elem_ptr ptr, " & To_String (Vt_R) & ", " & Img (Slot_Idx));
            Emit_Inst (Ctx.E, Fn_P & " = load.ptr " & Slot_P & ", align 8");
            Emit_Inst (Ctx.E, Fn_Ok & " = cmp_ne.ptr " & Fn_P & ", 0");
            Emit_Term (Ctx.E, "br " & Fn_Ok & ", " & L_Call & ", " & L_Done);

            Emit_Label (Ctx.E, L_Call);
            Emit_Indirect_Call_Or_Invoke (Ctx, "@__ada_ctrl_sig", Fn_P, Obj_Ptr, "void", Dummy);
            Emit_Term (Ctx.E, "jmp " & L_Done);

            Emit_Label (Ctx.E, L_Done);
            return;
         end;
      end if;

      -- Specific controlled type direct call
      if Node_Valid (Prim_Decl) and then not Is_Base_Finalization_Noop (Prim_Decl) then
         declare
            SInfo : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Prim_Decl);
         begin
            Ensure_Extern_Subp (Ctx, SInfo);
            Emit_Call_Or_Invoke (Ctx, To_String (SInfo.Pir_Name), Obj_Ptr, "void", Dummy);
         end;
      end if;
   end Emit_Controlled_Call;

   function Type_Needs_Default_Init (Ctx : in out Context; T : Node_Id) return Boolean is
      TI : constant Type_Info := Get_Type_Info (Ctx, T);
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      if TI.Kind = TK_Scalar then
         return Is_Access (T);
      elsif TI.Kind in TK_Record | TK_Protected | TK_Task | TK_Fat_Subp then
         return True;
      elsif TI.Kind = TK_Constrained_Array then
         return Type_Needs_Default_Init (Ctx, Array_Component_Type (T));
      end if;
      return False;
   end Type_Needs_Default_Init;

   function Has_Controlled_Parts (Ctx : in out Context; T : Node_Id) return Boolean is
      TI : constant Type_Info := Get_Type_Info (Ctx, T);
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem.all, T) then
         return True;
      end if;
      if TI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
         return Has_Controlled_Parts (Ctx, Array_Component_Type (T));
      elsif TI.Kind = TK_Record then
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, T, Comps);
            for C of Comps loop
               if not C.In_Variant and then Has_Controlled_Parts (Ctx, C.Comp_Type) then
                  return True;
               end if;
            end loop;
         end;
      end if;
      return False;
   end Has_Controlled_Parts;

   procedure Emit_Deep_Adjust (Ctx : in out Context; Obj_Ptr : String; Obj_Type : Node_Id);
   procedure Emit_Register_Single_Finalizer
     (Ctx        : in out Context;
      Obj_Ptr    : String;
      Obj_Type   : Node_Id;
      Scope_Mark : String := "");
   procedure Register_Heap_Finalizer
     (Ctx      : in out Context;
      Acc_Type : Node_Id;
      Heap_Ptr : String;
      Obj_Type : Node_Id);
   procedure Emit_Default_Init_Impl
     (Ctx            : in out Context;
      Dst_Ptr        : String;
      Dst_Type       : Node_Id;
      Activate_Tasks : Boolean;
      Skip_Fin_Reg   : Boolean;
      Skip_Discs     : Boolean);

   -- =========================================================================
   -- Helper: Emit Expanded Name (Package.Var / Enum / Number / Constant)
   -- =========================================================================

   function Lookup_Var
     (Ctx  : Context;
      Def  : Node_Id;
      Decl : Node_Id;
      V    : out Var_Info) return Boolean
   is
      Cur : Var_Maps.Cursor;
   begin
      if Node_Valid (Def) then
         Cur := Ctx.Vars.Find (Def);
         if Var_Maps.Has_Element (Cur) then
            V := Var_Maps.Element (Cur);
            return True;
         end if;
      end if;
      if Node_Valid (Decl) then
         Cur := Ctx.Vars.Find (Decl);
         if Var_Maps.Has_Element (Cur) then
            V := Var_Maps.Element (Cur);
            return True;
         end if;
         declare
            DN : constant Node_Id := First_Def_Name (Decl);
         begin
            if Node_Valid (DN) then
               Cur := Ctx.Vars.Find (DN);
               if Var_Maps.Has_Element (Cur) then
                  V := Var_Maps.Element (Cur);
                  return True;
               end if;
            end if;
         end;
      end if;
      V := (others => <>);
      return False;
   end Lookup_Var;

   function Emit_Var_Expr
     (Ctx       : in out Context;
      V         : Var_Info;
      As_LValue : Boolean) return Expr_Val
   is
      Res : Expr_Val;
   begin
      case V.Kind is
         when VK_Const_Int =>
            Res.Kind     := EK_Scalar;
            Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, V.Const_I64, To_String (V.Pir_Type)));
            Res.Pir_Type := V.Pir_Type;
            Res.Ada_Type := V.Ada_Type;
            Res.Align    := Safe_Align (V.Align);
            return Res;

         when VK_Const_Float =>
            Res.Kind     := EK_Scalar;
            Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, V.Const_F64, To_String (V.Pir_Type)));
            Res.Pir_Type := V.Pir_Type;
            Res.Ada_Type := V.Ada_Type;
            Res.Align    := Safe_Align (V.Align);
            return Res;

         when VK_Param_Val =>
            Res.Kind     := EK_Scalar;
            Res.Reg      := V.Pir_Name;
            Res.Pir_Type := V.Pir_Type;
            Res.Ada_Type := V.Ada_Type;
            Res.Align    := Safe_Align (V.Align);
            return Res;

         when VK_Uncon_Array_Param | VK_Dyn_Array =>
            if V.Has_Desc and then Length (V.Desc_Global) > 0 then
               declare
                  Dp : constant String := Next_Reg (Ctx.E, "adg");
               begin
                  Emit_Inst (Ctx.E, Dp & " = addr " & To_String (V.Desc_Global));
                  A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Dp, V.Ada_Type, Res);
                  return Res;
               end;
            elsif V.Has_Desc then
               declare
                  Dp : constant String := Emit_Var_Addr (Ctx, V);
               begin
                  A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Dp, V.Ada_Type, Res);
                  return Res;
               end;
            else
               declare
                  Ptr_R : constant String :=
                    (if V.Kind = VK_Uncon_Array_Param and then Length (V.Pir_Name) > 0
                     then To_String (V.Pir_Name)
                     else Emit_Var_Addr (Ctx, V));
               begin
                  Res.Kind       := EK_Slice;
                  Res.Reg        := To_Unbounded_String (Ptr_R);
                  Res.Pir_Type   := To_Unbounded_String ("ptr");
                  Res.Ada_Type   := V.Ada_Type;
                  Res.Align      := Safe_Align (V.Align);
                  Res.NDims      := V.NDims;
                  Res.First_Regs := V.First_Regs;
                  Res.Last_Regs  := V.Last_Regs;
                  return Res;
               end;
            end if;

         when VK_Global | VK_Global_Ptr | VK_Local_Alloca | VK_Local_Ptr | VK_Param_Ptr =>
            declare
               Addr_R : constant String    := Emit_Var_Addr (Ctx, V);
               V_TI   : constant Type_Info := Get_Type_Info (Ctx, V.Ada_Type);
            begin
               if V.Has_Desc and then V_TI.Kind = TK_Unconstrained_Array then
                  A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Addr_R, V.Ada_Type, Res);
                  return Res;
               elsif As_LValue or else V_TI.Kind /= TK_Scalar then
                  if V_TI.Kind = TK_Unconstrained_Array and then V.NDims > 0 then
                     Res.Kind       := EK_Slice;
                     Res.First_Regs := V.First_Regs;
                     Res.Last_Regs  := V.Last_Regs;
                  elsif V_TI.Kind = TK_Fat_Subp then
                     Res.Kind := EK_Fat_Subp;
                  else
                     Res.Kind := EK_Addr;
                  end if;
                  Res.Reg      := To_Unbounded_String (Addr_R);
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Ada_Type := V.Ada_Type;
                  Res.Align    := Safe_Align (V.Align);
                  Res.NDims    := (if V.NDims > 0 then V.NDims else V_TI.NDims);
                  return Res;
               else
                  declare
                     Vol   : constant String := (if V.Is_Volatile then " [volatile]" else "");
                     Ld_R  : constant String := Next_Reg (Ctx.E, "vld");
                     Pir_T : constant String :=
                       (if Length (V.Pir_Type) > 0 then To_String (V.Pir_Type)
                        else To_String (V_TI.Pir_Type));
                  begin
                     Emit_Inst (Ctx.E, Ld_R & " = load." & Pir_T & " " & Addr_R & ", align " & Img (Safe_Align (V.Align)) & Vol);
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Ld_R);
                     Res.Pir_Type := To_Unbounded_String (Pir_T);
                     Res.Ada_Type := V.Ada_Type;
                     Res.Align    := Safe_Align (V.Align);
                     return Res;
                  end;
               end if;
            end;
      end case;
   end Emit_Var_Expr;

   function Emit_Expanded_Name
     (Ctx       : in out Context;
      Node      : Node_Id;
      Sel_Def   : Node_Id;
      As_LValue : Boolean) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Sel_Decl : constant Node_Id  :=
        (if Node_Valid (Sel_Def) and then Get_Node (Sel_Def).Elem_Kind = A_Defining_Name
         then Decl_Of_Def_Name (Sel_Def)
         else Sel_Def);
      Decl_R   : constant Node_Rec := (if Node_Valid (Sel_Decl) then Get_Node (Sel_Decl) else (others => <>));
      V        : Var_Info;
      Res      : Expr_Val;
   begin
      -- 1. Parameterless function call (e.g. Pkg.Get_Value)
      if Node_Valid (Sel_Decl)
        and then Decl_R.Decl_Kind in A_Function_Declaration
                                   | A_Function_Body_Declaration
                                   | A_Function_Renaming_Declaration
      then
         return A95_CG_Expr.Call.Emit_Subp_Call (Ctx, Node, Is_Func => True);
      end if;

      -- 2. Enumeration literal (e.g. Standard.True, Pkg.Red, ASCII.LF)
      if Node_Valid (Sel_Def)
        and then (Get_Node (Sel_Def).Def_Name_Kind in A_Defining_Enumeration_Literal | A_Defining_Character_Literal
                  or else (Node_Valid (Sel_Decl) and then Decl_R.Decl_Kind = An_Enumeration_Literal_Specification))
      then
         declare
            Enum_T : constant Node_Id   := (if Node_Valid (Rec.Sem_Type) then Rec.Sem_Type else Get_Node (Sel_Def).Sem_Type);
            TI     : constant Type_Info := Get_Type_Info (Ctx, Enum_T);
            Val    : Integer_64         := 0;
            Found  : Boolean            := False;
         begin
            if Has_Sem (Sel_Def) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Sel_Def);
               begin
                  if SI.Has_Enum_Rep then
                     Val   := SI.Enum_Rep_Val;
                     Found := True;
                  elsif SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Enum then
                     Val   := SI.Static_Val.Enum_Pos;
                     Found := True;
                  elsif SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Int then
                     Val   := A95_Univ.To_I64 (SI.Static_Val.Int_Val);
                     Found := True;
                  end if;
               end;
            end if;
            if not Found and then Node_Valid (Node) and then Has_Sem (Node) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Node);
               begin
                  if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Enum then
                     Val   := SI.Static_Val.Enum_Pos;
                     Found := True;
                  elsif SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Int then
                     Val   := A95_Univ.To_I64 (SI.Static_Val.Int_Val);
                     Found := True;
                  end if;
               end;
            end if;
            if not Found and then Node_Valid (Enum_T) then
               declare
                  FT : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Enum_T));
                  TD : constant Node_Id := (if Node_Valid (FT) then Get_Node (FT).C2 else Nil_Node_Id);
               begin
                  if Node_Valid (TD)
                    and then Get_Node (TD).Type_Kind = An_Enumeration_Type_Definition
                  then
                     declare
                        Lits : constant List_Slice := Get_Node (TD).L1;
                     begin
                        for K in 1 .. List_Length (Lits) loop
                           declare
                              LD : constant Node_Id := List_Item (Lits, K);
                           begin
                              if LD = Sel_Decl or else First_Def_Name (LD) = Sel_Def then
                                 Val   := Integer_64 (K - 1);
                                 Found := True;
                                 exit;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end if;
            Res.Kind     := EK_Scalar;
            Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, To_String (TI.Pir_Type), "en"));
            Res.Pir_Type := TI.Pir_Type;
            Res.Ada_Type := Enum_T;
            Res.Align    := Safe_Align (TI.Align);
            return Res;
         end;
      end if;

      -- 3. Named number (Pkg.Pi, Pkg.Max_Count)
      if Node_Valid (Sel_Decl)
        and then Decl_R.Decl_Kind in An_Integer_Number_Declaration | A_Real_Number_Declaration
      then
         declare
            T  : constant Node_Id   := (if Node_Valid (Rec.Sem_Type) then Rec.Sem_Type else Get_Node (Sel_Def).Sem_Type);
            TI : constant Type_Info := Get_Type_Info (Ctx, T);
         begin
            if Has_Sem (Sel_Def) and then Get_Sem (Ctx.Sem.all, Sel_Def).Has_Static_Val then
               declare
                  SV : constant A95_Univ.Static_Val := Get_Sem (Ctx.Sem.all, Sel_Def).Static_Val;
               begin
                  if SV.Kind = SV_Int then
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (SV.Int_Val), To_String (TI.Pir_Type)));
                     Res.Pir_Type := TI.Pir_Type;
                     Res.Ada_Type := T;
                     Res.Align    := Safe_Align (TI.Align);
                     return Res;
                  elsif SV.Kind = SV_Real then
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, A95_Univ.To_F64 (SV.Real_Val), To_String (TI.Pir_Type)));
                     Res.Pir_Type := TI.Pir_Type;
                     Res.Ada_Type := T;
                     Res.Align    := Safe_Align (TI.Align);
                     return Res;
                  end if;
               end;
            end if;
            if Node_Valid (Decl_R.C2) then
               return Emit_Expr (Ctx, Decl_R.C2, T);
            end if;
         end;
      end if;

      -- 4. Object renaming: follow renamed entity if not registered directly in Ctx.Vars
      if Lookup_Var (Ctx, Sel_Def, Sel_Decl, V) then
         return Emit_Var_Expr (Ctx, V, As_LValue);
      end if;

      -- Check deferred constant completion (Sem_Body)
      if Node_Valid (Sel_Decl)
        and then Decl_R.Decl_Kind = A_Deferred_Constant_Declaration
        and then Node_Valid (Decl_R.Sem_Body)
      then
         if Lookup_Var (Ctx, First_Def_Name (Decl_R.Sem_Body), Decl_R.Sem_Body, V) then
            return Emit_Var_Expr (Ctx, V, As_LValue);
         end if;
      end if;

      if Node_Valid (Sel_Decl)
        and then Decl_R.Decl_Kind = An_Object_Renaming_Declaration
        and then Node_Valid (Decl_R.C2)
      then
         if As_LValue then
            return Emit_LValue (Ctx, Decl_R.C2);
         else
            return Emit_Expr (Ctx, Decl_R.C2);
         end if;
      end if;

      -- 5. Static constant value (e.g. ASCII.LF or package constant from another unit)
      if not As_LValue and then Node_Valid (Node) and then Has_Sem (Node)
        and then Get_Sem (Ctx.Sem.all, Node).Has_Static_Val
      then
         declare
            SV : constant A95_Univ.Static_Val := Get_Sem (Ctx.Sem.all, Node).Static_Val;
            T  : constant Node_Id             := Rec.Sem_Type;
            TI : constant Type_Info           := Get_Type_Info (Ctx, T);
         begin
            if SV.Kind = SV_Int then
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (SV.Int_Val), To_String (TI.Pir_Type)));
               Res.Pir_Type := TI.Pir_Type;
               Res.Ada_Type := T;
               Res.Align    := Safe_Align (TI.Align);
               return Res;
            elsif SV.Kind = SV_Enum then
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, SV.Enum_Pos, To_String (TI.Pir_Type)));
               Res.Pir_Type := TI.Pir_Type;
               Res.Ada_Type := T;
               Res.Align    := Safe_Align (TI.Align);
               return Res;
            elsif SV.Kind = SV_Real then
               Res.Kind     := EK_Scalar;
               Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, A95_Univ.To_F64 (SV.Real_Val), To_String (TI.Pir_Type)));
               Res.Pir_Type := TI.Pir_Type;
               Res.Ada_Type := T;
               Res.Align    := Safe_Align (TI.Align);
               return Res;
            end if;
         end;
      end if;

      -- 6. External package-level global variable/constant from another compilation unit
      declare
         Obj_T   : constant Node_Id   :=
           (if Node_Valid (Rec.Sem_Type) then Rec.Sem_Type
            elsif Node_Valid (Sel_Def) and then Node_Valid (Get_Node (Sel_Def).Sem_Type) then Get_Node (Sel_Def).Sem_Type
            else Nil_Node_Id);
          TI      : constant Type_Info := Get_Type_Info (Ctx, Obj_T);
          Sym_Key : constant Node_Id   := (if Node_Valid (Sel_Def) then Sel_Def else Sel_Decl);
          Sym     : constant String    := Global_Var_Sym (Ctx, Sym_Key);
          Addr_R  : constant String    := Next_Reg (Ctx.E, "extg");
       begin
          if TI.Kind = TK_Unconstrained_Array then
             declare
                Desc_Ty : constant String := Get_Arr_Desc_Type (Ctx, (if TI.NDims > 0 then TI.NDims else 1));
             begin
                Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & Desc_Ty);
                Emit_Inst (Ctx.E, Addr_R & " = addr " & Sym);
                A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Addr_R, Obj_T, Res);
                return Res;
             end;
          else
             declare
                G_Ty : constant String :=
                  (if Length (TI.Pir_Type) > 0 then To_String (TI.Pir_Type)
                   elsif TI.Byte_Size > 0 then "[" & Img (TI.Byte_Size) & " x i8]"
                   else "i64");
             begin
                Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & G_Ty);
                Emit_Inst (Ctx.E, Addr_R & " = addr " & Sym);
                if As_LValue or else TI.Kind /= TK_Scalar then
                   Res.Kind     := (if TI.Kind = TK_Fat_Subp then EK_Fat_Subp else EK_Addr);
                   Res.Reg      := To_Unbounded_String (Addr_R);
                   Res.Pir_Type :=
                     (if As_LValue then To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, TI))
                      else To_Unbounded_String ("ptr"));
                   Res.Ada_Type := Obj_T;
                   Res.Align    := Safe_Align (TI.Align);
                   Res.NDims    := TI.NDims;
                   return Res;
               else
                  declare
                     Ld_R : constant String := Next_Reg (Ctx.E, "eld");
                  begin
                     Emit_Inst (Ctx.E, Ld_R & " = load." & To_String (TI.Pir_Type) & " " & Addr_R & ", align " & Img (Safe_Align (TI.Align)));
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (Ld_R);
                     Res.Pir_Type := TI.Pir_Type;
                     Res.Ada_Type := Obj_T;
                     Res.Align    := Safe_Align (TI.Align);
                     return Res;
                  end;
               end if;
            end;
         end if;
      end;
   end Emit_Expanded_Name;

   -- =========================================================================
   -- Emit_Selected_Component
   -- =========================================================================

   function Emit_Selected_Component
     (Ctx       : in out Context;
      Node      : Node_Id;
      As_LValue : Boolean := False) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Pfx_Rec  : constant Node_Rec := Get_Node (Rec.C1);
      Sel_Rec  : constant Node_Rec := (if Node_Valid (Rec.C2) then Get_Node (Rec.C2) else (others => <>));
      Sel_Def  : constant Node_Id  := (if Node_Valid (Sel_Rec.Sem_Def) then Sel_Rec.Sem_Def else Rec.Sem_Def);
      Is_Exp   : Boolean           := False;
   begin
      -- Detect package/subprogram/block/loop expanded name vs record component selection
      declare
         Sel_Is_Record_Comp : Boolean := False;
      begin
         if Node_Valid (Sel_Def) then
            declare
               SD : constant Node_Id :=
                 (if Get_Node (Sel_Def).Elem_Kind = A_Defining_Name then Decl_Of_Def_Name (Sel_Def) else Sel_Def);
            begin
               if Node_Valid (SD) then
                  if Get_Node (SD).Decl_Kind in A_Component_Declaration | A_Discriminant_Specification then
                     Sel_Is_Record_Comp := True;
                  else
                     Is_Exp := True;
                  end if;
               end if;
            end;
         end if;

         if not Is_Exp and then not Sel_Is_Record_Comp and then Node_Valid (Pfx_Rec.Sem_Def) then
            declare
               PD : constant Node_Id :=
                 (if Get_Node (Pfx_Rec.Sem_Def).Elem_Kind = A_Defining_Name
                  then Decl_Of_Def_Name (Pfx_Rec.Sem_Def)
                  else Pfx_Rec.Sem_Def);
            begin
               if Node_Valid (PD) then
                  declare
                     PK : constant Asis.Declaration_Kinds := Get_Node (PD).Decl_Kind;
                  begin
                     if PK in A_Package_Declaration
                            | A_Package_Body_Declaration
                            | A_Package_Renaming_Declaration
                            | A_Package_Instantiation
                            | A_Generic_Package_Declaration
                            | A_Procedure_Declaration
                            | A_Procedure_Body_Declaration
                            | A_Function_Declaration
                            | A_Function_Body_Declaration
                     then
                        Is_Exp := True;
                     end if;
                  end;
               end if;
            end;
         end if;
      end;

      if Is_Exp then
         return Emit_Expanded_Name (Ctx, Node, Sel_Def, As_LValue);
      end if;

      -- Record / tagged / protected / task component or discriminant access
      declare
         Pfx_Type : constant Node_Id := Pfx_Rec.Sem_Type;
         Rec_Ptr  : Unbounded_String;
         Rec_Type : Node_Id          := Nil_Node_Id;
         Comp_Def : Node_Id          := Sel_Def;
         Found    : Boolean          := False;
         FE       : Field_Entry;
      begin
         if Node_Valid (Pfx_Type) and then Is_Access (Pfx_Type) then
            -- Implicit dereference for access-to-record
            declare
               Ptr_V : constant Expr_Val := Emit_Expr (Ctx, Rec.C1);
            begin
               Emit_Null_Check (Ctx, To_String (Ptr_V.Reg));
               Rec_Ptr  := Ptr_V.Reg;
               Rec_Type := Designated_Type (Pfx_Type);
            end;
         else
            declare
               Pfx_V : constant Expr_Val :=
                 (if As_LValue then Emit_LValue (Ctx, Rec.C1) else Emit_Expr (Ctx, Rec.C1));
            begin
               Rec_Ptr  := Pfx_V.Reg;
               Rec_Type := (if Node_Valid (Pfx_V.Ada_Type) then Pfx_V.Ada_Type else Pfx_Type);
            end;
         end if;

         -- Task discriminant selection (W.Id -> @__ada_task_disc(tcb) + disc offset)
         if Node_Valid (Rec_Type)
           and then (Get_Type_Info (Ctx, Rec_Type).Kind = TK_Task or else Is_Task_Type (Rec_Type))
         then
            declare
               Task_Decl : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Rec_Type));
               TR        : constant Node_Rec := Get_Node (Task_Decl);
               Tcb_R     : Unbounded_String := Rec_Ptr;
               Disc_Ptr  : Unbounded_String;
               Sel_Nm    : constant String :=
                 (if Node_Valid (Rec.C2) then To_Lower (Name_Text (Sel_Rec.Name)) else "");
               Cur_Off   : Natural := 0;
               Found_D   : Boolean := False;
               D_Off     : Natural := 0;
               D_Type    : Node_Id := Nil_Node_Id;
            begin
               -- If accessed via access-to-task or LValue, load the TCB ptr cell
               if (Node_Valid (Pfx_Type) and then Is_Access (Pfx_Type)) or else As_LValue then
                  declare
                     LD : constant String := Next_Reg (Ctx.E, "tcb");
                  begin
                     Emit_Inst (Ctx.E, LD & " = load.ptr " & To_String (Rec_Ptr) & ", align 8");
                     Tcb_R := To_Unbounded_String (LD);
                  end;
               end if;

               if Node_Valid (TR.C1) and then Get_Node (TR.C1).Def_Kind = A_Known_Discriminant_Part then
                  declare
                     DL : constant List_Slice := Get_Node (TR.C1).L1;
                  begin
                     for I in 1 .. List_Length (DL) loop
                        declare
                           DS   : constant Node_Id  := List_Item (DL, I);
                           DSR  : constant Node_Rec := Get_Node (DS);
                           DT   : constant Node_Id  := Resolve_Component_Type (DS, Nil_Node_Id);
                           DTI  : constant Type_Info := Get_Type_Info (Ctx, DT);
                           DSz  : constant Natural  :=
                             (if DSR.Trait_Kind = An_Access_Definition_Trait then 8 else Elem_Storage_Size (DTI));
                           DAln : constant Positive :=
                             (if DSR.Trait_Kind = An_Access_Definition_Trait then 8 else Safe_Align (Elem_Storage_Align (DTI)));
                        begin
                           for J in 1 .. List_Length (DSR.L1) loop
                              declare
                                 DN  : constant Node_Id := List_Item (DSR.L1, J);
                                 Off : constant Natural := ((Cur_Off + DAln - 1) / DAln) * DAln;
                              begin
                                 if (Node_Valid (Comp_Def) and then (DN = Comp_Def or else DS = Comp_Def))
                                   or else (Sel_Nm'Length > 0 and then To_Lower (Name_Text (Get_Node (DN).Name)) = Sel_Nm)
                                 then
                                    Found_D := True;
                                    D_Off   := Off;
                                    D_Type  := (if Node_Valid (Rec.Sem_Type) then Rec.Sem_Type else DT);
                                    exit;
                                 end if;
                                 Cur_Off := Off + DSz;
                              end;
                           end loop;
                           exit when Found_D;
                        end;
                     end loop;
                  end;
               end if;

               Emit_Call_Or_Invoke (Ctx, "@__ada_task_disc", To_String (Tcb_R), "ptr", Disc_Ptr, Nounwind => True);
               declare
                  DTI  : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                  FP   : constant String    := Emit_Field_Addr (Ctx, To_String (Disc_Ptr), D_Off);
                  SP   : constant String    := Elem_Storage_Pir_Type (Ctx, DTI);
                  Aln  : constant Positive  := Safe_Align (Elem_Storage_Align (DTI));
                  Raw  : constant String    := Next_Reg (Ctx.E, "tdisc");
                  ValR : Unbounded_String;
                  Res  : Expr_Val;
               begin
                  if As_LValue then
                     Res.Kind     := EK_Addr;
                     Res.Reg      := To_Unbounded_String (FP);
                     Res.Pir_Type := To_Unbounded_String (SP);
                     Res.Ada_Type := D_Type;
                     Res.Align    := Aln;
                     return Res;
                  else
                     Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & FP & ", align " & Img (Aln));
                     if SP /= To_String (DTI.Pir_Type) then
                        ValR := To_Unbounded_String (Emit_Int_Convert (Ctx, Raw, SP, To_String (DTI.Pir_Type), DTI.Is_Unsigned));
                     else
                        ValR := To_Unbounded_String (Raw);
                     end if;
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := ValR;
                     Res.Pir_Type := DTI.Pir_Type;
                     Res.Ada_Type := D_Type;
                     Res.Align    := Safe_Align (DTI.Align);
                     return Res;
                  end if;
               end;
            end;
         end if;

         -- If Comp_Def is missing, look up by selector name in Rec_Type's components
         if not Node_Valid (Comp_Def) and then Node_Valid (Rec.C2) then
            declare
               Sel_Nm : constant String := To_Lower (Name_Text (Sel_Rec.Name));
               Comps  : Comp_Vecs.Vector;
            begin
               Collect_Record_Components (Ctx, Rec_Type, Comps);
               for C of Comps loop
                  if Node_Valid (C.Def_Node)
                    and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Sel_Nm
                  then
                     Comp_Def := C.Def_Node;
                     exit;
                  end if;
               end loop;
            end;
         end if;

         Lookup_Field (Ctx, Rec_Type, Comp_Def, Found, FE);

         -- Fallback lookup by selector name across components if Comp_Def belonged to another view
         if not Found and then Node_Valid (Rec.C2) then
            declare
               Sel_Nm : constant String := To_Lower (Name_Text (Sel_Rec.Name));
               Comps  : Comp_Vecs.Vector;
            begin
               Collect_Record_Components (Ctx, Rec_Type, Comps);
               for C of Comps loop
                  if Node_Valid (C.Def_Node)
                    and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Sel_Nm
                  then
                     Lookup_Field (Ctx, Rec_Type, C.Def_Node, Found, FE);
                     if Found then
                        Comp_Def := C.Def_Node;
                        exit;
                     end if;
                  end if;
               end loop;
            end;
         end if;

         -- RM 4.1.3(15): Variant record component access discriminant check
         if Found and then FE.In_Variant and then Ctx.Enable_Checks and then Node_Valid (Comp_Def) then
            declare
               Cur : Node_Id :=
                 (if Get_Node (Comp_Def).Elem_Kind = A_Defining_Name
                  then Decl_Of_Def_Name (Comp_Def) else Comp_Def);
               Comps_D : Comp_Vecs.Vector;
               Collected_D : Boolean := False;
            begin
               while Node_Valid (Cur) loop
                  declare
                     CR : constant Node_Rec := Get_Node (Cur);
                  begin
                     exit when CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Record_Definition;
                     exit when CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = An_Ordinary_Type_Declaration;
                     if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Variant then
                        declare
                           VP_Node : constant Node_Id := CR.Parent;
                        begin
                           if Node_Valid (VP_Node) and then Get_Node (VP_Node).Def_Kind = A_Variant_Part then
                              declare
                                 VPR     : constant Node_Rec := Get_Node (VP_Node);
                                 D_Name  : constant Node_Id  := VPR.C1;
                                 D_Def   : Node_Id := (if Node_Valid (D_Name) then Get_Node (D_Name).Sem_Def else Nil_Node_Id);
                                 D_Type  : Node_Id := Nil_Node_Id;
                                 D_Found : Boolean := False;
                                 D_FE    : Field_Entry;
                              begin
                                 if not Collected_D then
                                    Collect_Record_Components (Ctx, Rec_Type, Comps_D);
                                    Collected_D := True;
                                 end if;
                                 if not Node_Valid (D_Def) and then Node_Valid (D_Name) then
                                    declare
                                       Nm : constant String := To_Lower (Name_Text (Get_Node (D_Name).Name));
                                    begin
                                       for C of Comps_D loop
                                          if C.Is_Disc and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Nm then
                                             D_Def  := C.Def_Node;
                                             D_Type := C.Comp_Type;
                                             exit;
                                          end if;
                                       end loop;
                                    end;
                                 elsif Node_Valid (D_Def) then
                                    D_Type := Get_Node (D_Def).Sem_Type;
                                    if not Node_Valid (D_Type) then
                                       for C of Comps_D loop
                                          if C.Is_Disc and then (C.Def_Node = D_Def or else C.Decl_Node = D_Def) then
                                             D_Type := C.Comp_Type;
                                             exit;
                                          end if;
                                       end loop;
                                    end if;
                                 end if;
                                 Lookup_Field (Ctx, Rec_Type, D_Def, D_Found, D_FE);
                                 if D_Found and then Node_Valid (D_Type) then
                                    declare
                                       D_TI    : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                                       DP      : constant String    := Emit_Field_Addr (Ctx, To_String (Rec_Ptr), D_FE.Byte_Offset);
                                       Raw     : constant String    := Emit_Load_Scalar_Field (Ctx, DP, D_FE, D_TI, D_Type);
                                       D_Val64 : constant Unbounded_String :=
                                         To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, To_String (D_TI.Pir_Type), D_TI.Is_Unsigned));
                                       Has_Oth : Boolean := False;
                                       Own_M   : Unbounded_String;
                                    begin
                                       Own_M   := To_Unbounded_String (Eval_Variant_Choices_Match (Ctx, Cur, To_String (D_Val64), D_Type, Has_Oth));
                                       if Has_Oth then
                                          -- Others variant: active iff NO preceding variant matched!
                                          declare
                                             Prev_M : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "vpm"));
                                             Dummy_O : Boolean;
                                          begin
                                             for V_Idx in 1 .. List_Length (VPR.L1) loop
                                                declare
                                                   VN : constant Node_Id := List_Item (VPR.L1, V_Idx);
                                                begin
                                                   exit when VN = Cur;
                                                   declare
                                                      VM : constant String := Eval_Variant_Choices_Match (Ctx, VN, To_String (D_Val64), D_Type, Dummy_O);
                                                      OR_R : constant String := Next_Reg (Ctx.E, "vpo");
                                                   begin
                                                      Emit_Inst (Ctx.E, OR_R & " = or.i8 " & To_String (Prev_M) & ", " & VM);
                                                      Prev_M := To_Unbounded_String (OR_R);
                                                   end;
                                                end;
                                             end loop;
                                             Emit_Check_Fail_If (Ctx, To_String (Prev_M), Constraint_Error_Tag (Ctx));
                                          end;
                                       else
                                          declare
                                             Not_M : constant String := Next_Reg (Ctx.E, "vnm");
                                          begin
                                             Emit_Inst (Ctx.E, Not_M & " = xor.i8 " & To_String (Own_M) & ", 1");
                                             Emit_Check_Fail_If (Ctx, Not_M, Constraint_Error_Tag (Ctx));
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                     Cur := CR.Parent;
                  end;
               end loop;
            end;
         end if;

         declare
            Comp_Type : constant Node_Id :=
              (if Node_Valid (Rec.Sem_Type) then Rec.Sem_Type
               elsif Node_Valid (Comp_Def) and then Node_Valid (Get_Node (Comp_Def).Sem_Type)
               then Get_Node (Comp_Def).Sem_Type
               else Nil_Node_Id);
            Comp_TI   : constant Type_Info := Get_Type_Info (Ctx, Comp_Type);
            F_Ptr     : constant String    := Emit_Field_Addr (Ctx, To_String (Rec_Ptr), FE.Byte_Offset);
            Res       : Expr_Val;
         begin
            -- Discriminant-dependent / dynamic array component stored inline as @AdaArrDesc
            if Comp_TI.Kind = TK_Unconstrained_Array
              or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
            then
               A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, F_Ptr, Comp_Type, Res);
               return Res;
            end if;

            if As_LValue then
               Res.Kind     := EK_Addr;
               Res.Reg      := To_Unbounded_String (F_Ptr);
               Res.Pir_Type := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, Comp_TI));
               Res.Ada_Type := Comp_Type;
               Res.Align    := (if FE.Has_Explicit_Offset then 1 else Safe_Align (Elem_Storage_Align (Comp_TI)));
               Res.NDims    := Comp_TI.NDims;
               if Found and then Is_Sub_Byte_Bitfield (FE, Comp_TI) then
                  Res.Is_Bit_Packed    := False;
                  Res.Is_Bitfield      := True;
                  Res.Bit_Off          := FE.Bit_Offset;
                  Res.Bit_Size         := FE.Bit_Size;
                  Res.Field_Span_Bytes := Natural'Max (FE.Field_Size, (FE.Bit_Offset + FE.Bit_Size + 7) / 8);
               end if;
               -- RM 3.8 / 4.1.3: Preserve constrained component subtype indication
               -- (both scalar range constraints like V : Integer range 1 .. N and
               --  constrained access components like P : Arr_Acc (1 .. Len))!
               if Node_Valid (Comp_Def) and then Comp_TI.Kind = TK_Scalar and then To_String (Comp_TI.Pir_Type) /= "ptr" then
                  declare
                     CDecl : constant Node_Id :=
                       (if Get_Node (Comp_Def).Elem_Kind = A_Defining_Name
                        then Decl_Of_Def_Name (Comp_Def) else Comp_Def);
                  begin
                     if Node_Valid (CDecl) and then Get_Node (CDecl).Elem_Kind = A_Declaration
                       and then Get_Node (CDecl).Decl_Kind = A_Component_Declaration
                       and then Node_Valid (Get_Node (CDecl).C1)
                     then
                        declare
                           C1 : Node_Id := Get_Node (CDecl).C1;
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
               if Node_Valid (Comp_Def) and then Comp_TI.Kind = TK_Scalar and then To_String (Comp_TI.Pir_Type) = "ptr" then
                  declare
                     CDecl : constant Node_Id :=
                       (if Get_Node (Comp_Def).Elem_Kind = A_Defining_Name
                        then Decl_Of_Def_Name (Comp_Def) else Comp_Def);
                     Sub_Ind : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (CDecl) and then Get_Node (CDecl).Elem_Kind = A_Declaration
                       and then Get_Node (CDecl).Decl_Kind = A_Component_Declaration
                       and then Node_Valid (Get_Node (CDecl).C1)
                     then
                        declare
                           C1 : Node_Id := Get_Node (CDecl).C1;
                        begin
                           if Get_Node (C1).Elem_Kind = A_Definition
                             and then Get_Node (C1).Def_Kind = A_Component_Definition
                             and then Node_Valid (Get_Node (C1).C1)
                           then
                              C1 := Get_Node (C1).C1;
                           end if;
                           if Node_Valid (C1)
                             and then Get_Node (C1).Elem_Kind = A_Definition
                             and then Get_Node (C1).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (C1).C2)
                             and then Get_Node (Get_Node (C1).C2).Constraint_Kind in
                               An_Index_Constraint | A_Discriminant_Constraint
                           then
                              Sub_Ind := C1;
                           end if;
                        end;
                     end if;
                     if Node_Valid (Sub_Ind) then
                        Res.Ada_Type := Sub_Ind;
                        declare
                           Constr : constant Node_Id  := Get_Node (Sub_Ind).C2;
                           CR     : constant Node_Rec := Get_Node (Constr);
                           Comps  : Comp_Vecs.Vector;
                           type Saved_D_Rec is record
                              Key      : Node_Id := Nil_Node_Id;
                              Had_Prev : Boolean := False;
                              Prev_Val : Var_Info;
                           end record;
                           package Saved_D_Vecs is new Ada.Containers.Vectors (Positive, Saved_D_Rec);
                           Saved_D : Saved_D_Vecs.Vector;
                        begin
                           Collect_Record_Components (Ctx, Rec_Type, Comps);
                           for C of Comps loop
                              if C.Is_Disc and then Node_Valid (C.Def_Node) then
                                 declare
                                    DF  : Boolean;
                                    DFE : Field_Entry;
                                 begin
                                    Lookup_Field (Ctx, Rec_Type, C.Def_Node, DF, DFE);
                                    if DF then
                                       declare
                                          DTI  : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                                          DP   : constant String    := Emit_Field_Addr (Ctx, To_String (Rec_Ptr), DFE.Byte_Offset);
                                          ValR : constant String    := Emit_Load_Scalar_Field (Ctx, DP, DFE, DTI, C.Comp_Type);
                                          VI   : Var_Info;
                                          SE   : Saved_D_Rec;
                                       begin
                                          VI.Kind     := VK_Param_Val;
                                          VI.Pir_Name := To_Unbounded_String (ValR);
                                          VI.Pir_Type := DTI.Pir_Type;
                                          VI.Ada_Type := C.Comp_Type;
                                          VI.Align    := Safe_Align (DTI.Align);
                                          SE.Key      := C.Def_Node;
                                          if Ctx.Vars.Contains (C.Def_Node) then
                                             SE.Had_Prev := True;
                                             SE.Prev_Val := Ctx.Vars.Element (C.Def_Node);
                                          end if;
                                          Saved_D.Append (SE);
                                          Ctx.Vars.Include (C.Def_Node, VI);
                                       end;
                                    end if;
                                 end;
                              end if;
                           end loop;

                            if CR.Constraint_Kind = An_Index_Constraint then
                              declare
                                 ND : constant Natural := Natural'Min (Max_Array_Dims, List_Length (CR.L1));
                              begin
                                 Res.NDims := ND;
                                 for D in 1 .. ND loop
                                    declare
                                       Rng_N : constant Node_Id := List_Item (CR.L1, D);
                                    begin
                                       -- Non-discriminant constraints frozen at type elaboration live in Ctx.Vars:
                                       -- NEVER re-evaluate them on component selection (RM 3.8(10))!
                                       if Ctx.Vars.Contains (Rng_N) then
                                          if Ctx.Dyn_Sub_Lo.Contains (Rng_N) and then Ctx.Dyn_Sub_Hi.Contains (Rng_N) then
                                             Res.First_Regs (D) := Ctx.Dyn_Sub_Lo.Element (Rng_N);
                                             Res.Last_Regs (D)  := Ctx.Dyn_Sub_Hi.Element (Rng_N);
                                          end if;
                                       else
                                          declare
                                             RPir    : Unbounded_String;
                                             RLo     : Unbounded_String;
                                             RHi     : Unbounded_String;
                                             Des_T   : constant Node_Id := Designated_Type (Comp_Type);
                                             Idx_T   : constant Node_Id :=
                                               (if Node_Valid (Des_T) then Array_Index_Type (Des_T, D) else Nil_Node_Id);
                                             Idx_Uns : constant Boolean :=
                                               (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                                                and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
                                          begin
                                             Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                                             if Length (RLo) > 0 and then Length (RHi) > 0 then
                                                declare
                                                   L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RLo), To_String (RPir), Idx_Uns);
                                                   H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RHi), To_String (RPir), Idx_Uns);
                                                begin
                                                   Res.First_Regs (D) := To_Unbounded_String (L64);
                                                   Res.Last_Regs (D)  := To_Unbounded_String (H64);
                                                   Ctx.Dyn_Sub_Lo.Include (Rng_N, To_Unbounded_String (L64));
                                                   Ctx.Dyn_Sub_Hi.Include (Rng_N, To_Unbounded_String (H64));
                                                end;
                                             end if;
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           elsif CR.Constraint_Kind = A_Discriminant_Constraint then
                              declare
                                 ND : constant Natural := Natural'Min (Max_Array_Dims, List_Length (CR.L1));
                              begin
                                 Res.NDims := ND;
                                 for D in 1 .. ND loop
                                    declare
                                       Assoc_N : constant Node_Id  := List_Item (CR.L1, D);
                                    begin
                                       if Ctx.Vars.Contains (Assoc_N) then
                                          if Ctx.Dyn_Sub_Lo.Contains (Assoc_N) then
                                             Res.First_Regs (D) := Ctx.Dyn_Sub_Lo.Element (Assoc_N);
                                          end if;
                                       else
                                          declare
                                             AR     : constant Node_Rec := Get_Node (Assoc_N);
                                             Expr_N : constant Node_Id  :=
                                               (if AR.Elem_Kind = An_Association then AR.C2 else Assoc_N);
                                             EV     : constant Expr_Val := Emit_Expr (Ctx, Expr_N);
                                             ETI    : constant Type_Info := Get_Type_Info (Ctx, EV.Ada_Type);
                                             V64    : constant String   :=
                                               Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), ETI.Is_Unsigned);
                                          begin
                                             Res.First_Regs (D) := To_Unbounded_String (V64);
                                             Ctx.Dyn_Sub_Lo.Include (Assoc_N, To_Unbounded_String (V64));
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;

                           for SE of Saved_D loop
                              if SE.Had_Prev then
                                 Ctx.Vars.Include (SE.Key, SE.Prev_Val);
                              else
                                 Ctx.Vars.Exclude (SE.Key);
                              end if;
                           end loop;
                        end;
                     end if;
                  end;
               end if;
               return Res;
            end if;

            if Comp_TI.Kind = TK_Scalar then
               declare
                  Val_R : constant String :=
                    (if Found then Emit_Load_Scalar_Field (Ctx, F_Ptr, FE, Comp_TI, Comp_Type)
                     else Emit_Load_Scalar_Field (Ctx, F_Ptr, (others => <>), Comp_TI, Comp_Type));
               begin
                  Res.Kind     := EK_Scalar;
                  Res.Reg      := To_Unbounded_String (Val_R);
                  Res.Pir_Type := Comp_TI.Pir_Type;
                  Res.Ada_Type := Comp_Type;
                  Res.Align    := Safe_Align (Comp_TI.Align);
                  return Res;
               end;
            else
               Res.Kind     := (if Comp_TI.Kind = TK_Fat_Subp then EK_Fat_Subp else EK_Addr);
               Res.Reg      := To_Unbounded_String (F_Ptr);
               Res.Pir_Type := To_Unbounded_String ("ptr");
               Res.Ada_Type := Comp_Type;
               Res.Align    := Safe_Align (Comp_TI.Align);
               Res.NDims    := Comp_TI.NDims;
               return Res;
            end if;
         end;
      end;
   end Emit_Selected_Component;

   -- =========================================================================
   -- Helper: Populate Record Associations into Comps
   -- =========================================================================

   procedure Populate_Record_Assocs
     (Ctx       : in out Context;
      Tmp_Ptr   : String;
      Rec_Type  : Node_Id;
      Assocs    : List_Slice;
      Comps     : Comp_Vecs.Vector;
      All_Comps : Comp_Vecs.Vector)
   is
      N_Comps     : constant Natural := Natural (Comps.Length);
      Assigned    : array (1 .. (if N_Comps > 0 then N_Comps else 1)) of Boolean := (others => False);
      Pos_Idx     : Natural := 0;
      Others_Expr : Node_Id := Nil_Node_Id;

      function Find_Comp_Index (Ch : Node_Id; In_Vec : Comp_Vecs.Vector) return Natural is
         CR     : constant Node_Rec := Get_Node (Ch);
         Ch_Def : constant Node_Id  := CR.Sem_Def;
         Ch_Nm  : constant String   := To_Lower (Name_Text (CR.Name));
      begin
         if Node_Valid (Ch_Def) then
            for K in 1 .. Natural (In_Vec.Length) loop
               declare
                  C : constant Comp_Entry := In_Vec.Element (K);
               begin
                  if C.Def_Node = Ch_Def or else C.Decl_Node = Ch_Def then
                     return K;
                  end if;
               end;
            end loop;
         end if;
         for K in 1 .. Natural (In_Vec.Length) loop
            declare
               C : constant Comp_Entry := In_Vec.Element (K);
            begin
               if Node_Valid (C.Def_Node)
                 and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Ch_Nm
               then
                  return K;
               end if;
            end;
         end loop;
         return 0;
      end Find_Comp_Index;
      procedure Store_Assoc_Into_Component (Comp : Comp_Entry; As_N, Val_Expr : Node_Id) is
      begin
         if Comp.Is_Disc and then Ctx.Dyn_Sub_Lo.Contains (As_N) then
            declare
               Found   : Boolean;
               FE      : Field_Entry;
               Comp_TI : constant Type_Info := Get_Type_Info (Ctx, Comp.Comp_Type);
               CV      : constant String    :=
                 Emit_Int_Convert
                   (Ctx, To_String (Ctx.Dyn_Sub_Lo.Element (As_N)), "i64",
                    To_String (Comp_TI.Pir_Type), Comp_TI.Is_Unsigned);
            begin
               Lookup_Field (Ctx, Rec_Type, Comp.Def_Node, Found, FE);
               if Found then
                  Emit_Store_Scalar_Field (Ctx, Emit_Field_Addr (Ctx, Tmp_Ptr, FE.Byte_Offset), FE, CV, Comp_TI);
                  return;
               end if;
            end;
         end if;
         Store_Expr_Into_Component (Ctx, Tmp_Ptr, Rec_Type, Comp, Val_Expr);
      end Store_Assoc_Into_Component;
   begin
      for I in 1 .. List_Length (Assocs) loop
         declare
            As_N : constant Node_Id  := List_Item (Assocs, I);
            As_R : constant Node_Rec := Get_Node (As_N);
            CLen : constant Natural  := List_Length (As_R.L1);
         begin
            if CLen = 0 then
               -- Positional component association
               Pos_Idx := Pos_Idx + 1;
               if Pos_Idx <= N_Comps then
                  Assigned (Pos_Idx) := True;
                  Store_Assoc_Into_Component (Comps.Element (Pos_Idx), As_N, As_R.C2);
               end if;
            else
               for J in 1 .. CLen loop
                  declare
                     Ch : constant Node_Id := List_Item (As_R.L1, J);
                  begin
                     if Get_Node (Ch).Def_Kind = An_Others_Choice then
                        Others_Expr := As_R.C2;
                     else
                        declare
                           Idx : constant Natural := Find_Comp_Index (Ch, Comps);
                        begin
                           if Idx > 0 then
                              Assigned (Idx) := True;
                              Store_Assoc_Into_Component (Comps.Element (Idx), As_N, As_R.C2);
                           else
                              declare
                                 AIdx : constant Natural := Find_Comp_Index (Ch, All_Comps);
                              begin
                                 if AIdx > 0 then
                                    Store_Assoc_Into_Component (All_Comps.Element (AIdx), As_N, As_R.C2);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end if;
         end;
      end loop;

      if Node_Valid (Others_Expr) then
         for K in 1 .. N_Comps loop
            if not Assigned (K) then
               declare
                  C : constant Comp_Entry := Comps.Element (K);
               begin
                  if not C.In_Variant then
                     Store_Expr_Into_Component (Ctx, Tmp_Ptr, Rec_Type, C, Others_Expr);
                  end if;
               end;
            end if;
         end loop;

         -- Also populate unassigned ACTIVE variant components (using discriminants already stored in Tmp_Ptr!)
         declare
            function Is_Comp_Assigned (Def_N : Node_Id) return Boolean is
            begin
               for K in 1 .. N_Comps loop
                  if Comps.Element (K).Def_Node = Def_N then
                     return Assigned (K);
                  end if;
               end loop;
               return False;
            end Is_Comp_Assigned;

            procedure Fill_Variant_Part_Others (VP_Node : Node_Id; Owner_Rec : Node_Id) is
               VPR     : constant Node_Rec := Get_Node (VP_Node);
               D_Name  : constant Node_Id  := VPR.C1;
               D_Def   : Node_Id := (if Node_Valid (D_Name) then Get_Node (D_Name).Sem_Def else Nil_Node_Id);
               D_Type  : Node_Id := Nil_Node_Id;
               D_Found : Boolean := False;
               D_FE    : Field_Entry;
               D_Val64 : Unbounded_String;
               VP_Done : constant String := Next_Label (Ctx.E, "ovp_dn");
            begin
               if not Node_Valid (D_Def) and then Node_Valid (D_Name) then
                  declare
                     Nm : constant String := To_Lower (Name_Text (Get_Node (D_Name).Name));
                  begin
                     for C of All_Comps loop
                        if C.Is_Disc and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Nm then
                           D_Def  := C.Def_Node;
                           D_Type := C.Comp_Type;
                           exit;
                        end if;
                     end loop;
                  end;
               elsif Node_Valid (D_Def) then
                  D_Type := Get_Node (D_Def).Sem_Type;
                  if not Node_Valid (D_Type) then
                     for C of All_Comps loop
                        if C.Is_Disc and then (C.Def_Node = D_Def or else C.Decl_Node = D_Def) then
                           D_Type := C.Comp_Type;
                           exit;
                        end if;
                     end loop;
                  end if;
               end if;
               Lookup_Field (Ctx, Rec_Type, D_Def, D_Found, D_FE);
               if not D_Found or else not Node_Valid (D_Type) then
                  return;
               end if;

               declare
                  D_TI : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                  DP   : constant String    := Emit_Field_Addr (Ctx, Tmp_Ptr, D_FE.Byte_Offset);
                  Raw  : constant String    := Emit_Load_Scalar_Field (Ctx, DP, D_FE, D_TI, D_Type);
               begin
                  D_Val64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, To_String (D_TI.Pir_Type), D_TI.Is_Unsigned));
               end;

               for V in 1 .. List_Length (VPR.L1) loop
                  declare
                     Var_N   : constant Node_Id  := List_Item (VPR.L1, V);
                     Var_R   : constant Node_Rec := Get_Node (Var_N);
                     Match_R : Unbounded_String  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "ovm"));
                     Is_Oth  : Boolean           := False;
                     Do_Var  : constant String   := Next_Label (Ctx.E, "ov_do");
                     Nxt_Var : constant String   := Next_Label (Ctx.E, "ov_nx");
                     D_Uns   : constant Boolean  := Get_Type_Info (Ctx, D_Type).Is_Unsigned;
                  begin
                     for K in 1 .. List_Length (Var_R.L1) loop
                        declare
                           Ch  : constant Node_Id  := List_Item (Var_R.L1, K);
                           ChR : constant Node_Rec := Get_Node (Ch);
                        begin
                           if ChR.Def_Kind = An_Others_Choice then
                              Is_Oth := True;
                           elsif ChR.Elem_Kind = A_Definition then
                              declare
                                 Pir_T, Lo_R, Hi_R : Unbounded_String;
                                 Lo64, Hi64 : Unbounded_String;
                                 Ge_R : constant String := Next_Reg (Ctx.E, "ovge");
                                 Le_R : constant String := Next_Reg (Ctx.E, "ovle");
                                 In_R : constant String := Next_Reg (Ctx.E, "ovin");
                                 NM   : constant String := Next_Reg (Ctx.E, "ovm");
                              begin
                                 Emit_Discrete_Range (Ctx, Ch, Pir_T, Lo_R, Hi_R);
                                 Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), D_Uns));
                                 Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), D_Uns));
                                 Emit_Inst (Ctx.E, Ge_R & " = cmp_ge_s.i64 " & To_String (D_Val64) & ", " & To_String (Lo64));
                                 Emit_Inst (Ctx.E, Le_R & " = cmp_le_s.i64 " & To_String (D_Val64) & ", " & To_String (Hi64));
                                 Emit_Inst (Ctx.E, In_R & " = and.i8 " & Ge_R & ", " & Le_R);
                                 Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & In_R);
                                 Match_R := To_Unbounded_String (NM);
                              end;
                           else
                              declare
                                 CV  : constant Expr_Val := Emit_Expr (Ctx, Ch, D_Type);
                                 C64 : constant String   := Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), D_Uns);
                                 Eq  : constant String   := Next_Reg (Ctx.E, "oveq");
                                 NM  : constant String   := Next_Reg (Ctx.E, "ovm");
                              begin
                                 Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & To_String (D_Val64) & ", " & C64);
                                 Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & Eq);
                                 Match_R := To_Unbounded_String (NM);
                              end;
                           end if;
                        end;
                     end loop;

                     if Is_Oth then
                        Emit_Term (Ctx.E, "jmp " & Do_Var);
                     else
                        Emit_Term (Ctx.E, "br " & To_String (Match_R) & ", " & Do_Var & ", " & Nxt_Var);
                     end if;

                     Emit_Label (Ctx.E, Do_Var);
                     for J in 1 .. List_Length (Var_R.L2) loop
                        declare
                           It : constant Node_Id  := List_Item (Var_R.L2, J);
                           IR : constant Node_Rec := Get_Node (It);
                        begin
                           if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                              for M in 1 .. List_Length (IR.L1) loop
                                 declare
                                    DN : constant Node_Id := List_Item (IR.L1, M);
                                 begin
                                    if not Is_Comp_Assigned (DN) then
                                       Store_Expr_Into_Component
                                         (Ctx, Tmp_Ptr, Rec_Type,
                                          (Def_Node     => DN,
                                           Decl_Node    => It,
                                           Comp_Type    => Resolve_Component_Type (It, DN),
                                           Default_Expr => IR.C2,
                                           Is_Disc      => False,
                                           In_Variant   => True,
                                           Owner_Rec    => Owner_Rec),
                                          Others_Expr);
                                    end if;
                                 end;
                              end loop;
                           elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                              Fill_Variant_Part_Others (It, Owner_Rec);
                           end if;
                        end;
                     end loop;
                     Emit_Term (Ctx.E, "jmp " & VP_Done);

                     if Is_Oth then
                        exit;
                     end if;
                     Emit_Label (Ctx.E, Nxt_Var);
                  end;
               end loop;

               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & VP_Done);
               end if;
               Emit_Label (Ctx.E, VP_Done);
            end Fill_Variant_Part_Others;

            Chain : Node_Vecs.Vector;
            Cur   : Node_Id := Unwrap_Record_Decl (Rec_Type);
            Depth : Natural := 0;
         begin
            while Node_Valid (Cur) and then Depth < 64 loop
               Chain.Append (Cur);
               Cur   := Get_Parent_Record_Type (Ctx, Cur);
               Depth := Depth + 1;
            end loop;
            for I in reverse 1 .. Natural (Chain.Length) loop
               declare
                  Rec_N : constant Node_Id  := Chain.Element (I);
                  RR    : constant Node_Rec := Get_Node (Rec_N);
                  RD    : Node_Id           := Nil_Node_Id;
               begin
                  if Node_Valid (RR.C2) then
                     declare
                        VD : constant Node_Rec := Get_Node (RR.C2);
                     begin
                        if VD.Def_Kind = A_Type_Definition then
                           if VD.Type_Kind in A_Record_Type_Definition | A_Tagged_Record_Type_Definition then
                              RD := VD.C1;
                           elsif VD.Type_Kind = A_Derived_Record_Extension_Definition then
                              RD := VD.C2;
                           end if;
                        end if;
                     end;
                  end if;
                  if Node_Valid (RD) and then Get_Node (RD).Def_Kind = A_Record_Definition then
                     for J in 1 .. List_Length (Get_Node (RD).L1) loop
                        declare
                           It : constant Node_Id := List_Item (Get_Node (RD).L1, J);
                        begin
                           if Get_Node (It).Elem_Kind = A_Definition
                             and then Get_Node (It).Def_Kind = A_Variant_Part
                           then
                              Fill_Variant_Part_Others (It, Rec_N);
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end loop;
         end;
      end if;
   end Populate_Record_Assocs;

   -- =========================================================================
   -- Emit_Record_Aggregate
   -- =========================================================================

   function Emit_Record_Aggregate
     (Ctx         : in out Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec      : constant Node_Rec  := Get_Node (Node);
      Rec_T    : constant Node_Id   := (if Node_Valid (Target_Type) then Target_Type else Rec.Sem_Type);
      Rec_TI   : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
      Alloc_Sz : constant Positive  := (if Rec_TI.Byte_Size > 0 then Rec_TI.Byte_Size else 1);
      Alloc_Al : constant Positive  := Safe_Align (Rec_TI.Align);
      Tmp_Ptr  : constant String    := Next_Reg (Ctx.E, "ragg");
      Comps    : Comp_Vecs.Vector;
      Res      : Expr_Val;
   begin
      Emit_Entry_Alloca (Ctx.E, Tmp_Ptr & " = alloca.ptr " & Img (Alloc_Sz) & ", align " & Img (Alloc_Al));
      Emit_Inst (Ctx.E, "memset " & Tmp_Ptr & ", 0, " & Img (Alloc_Sz) & ", align " & Img (Alloc_Al));

      if Rec_TI.Is_Tagged or else Is_Tagged (Rec_T) then
         Emit_Store_Tag (Ctx, Tmp_Ptr, Rec_T);
      end if;

      Collect_Record_Components (Ctx, Rec_T, Comps);
      Populate_Record_Assocs (Ctx, Tmp_Ptr, Rec_T, Rec.L1, Comps, Comps);

      -- RM 4.3.1(17), 3.7.2(3): Check discriminant-dependent constrained access
      -- component subtype compatibility even when aggregate supplies null!
      if Ctx.Enable_Checks and then not Is_Terminated (Ctx.E) then
         declare
            Has_Disc_Acc : Boolean := False;
         begin
            for C of Comps loop
               if not C.Is_Disc and then not C.In_Variant
                 and then Node_Valid (C.Comp_Type) and then Is_Access (C.Comp_Type)
                 and then Node_Valid (Component_Subtype_Indication (C))
               then
                  Has_Disc_Acc := True;
                  exit;
               end if;
            end loop;
            if Has_Disc_Acc then
               declare
                  type Saved_D_Rec is record
                     Key      : Node_Id := Nil_Node_Id;
                     Had_Prev : Boolean := False;
                     Prev_Val : Var_Info;
                  end record;
                  package Saved_D_Vecs is new Ada.Containers.Vectors (Positive, Saved_D_Rec);
                  Saved_D : Saved_D_Vecs.Vector;
               begin
                  for C of Comps loop
                     if C.Is_Disc and then Node_Valid (C.Def_Node) then
                        declare
                           DF  : Boolean;
                           DFE : Field_Entry;
                        begin
                           Lookup_Field (Ctx, Rec_T, C.Def_Node, DF, DFE);
                           if DF then
                              declare
                                 DTI  : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                                 DP   : constant String    := Emit_Field_Addr (Ctx, Tmp_Ptr, DFE.Byte_Offset);
                                 ValR : constant String    := Emit_Load_Scalar_Field (Ctx, DP, DFE, DTI, C.Comp_Type);
                                 VI   : Var_Info;
                                 SE   : Saved_D_Rec;
                              begin
                                 VI.Kind     := VK_Param_Val;
                                 VI.Pir_Name := To_Unbounded_String (ValR);
                                 VI.Pir_Type := DTI.Pir_Type;
                                 VI.Ada_Type := C.Comp_Type;
                                 VI.Align    := Safe_Align (DTI.Align);
                                 SE.Key      := C.Def_Node;
                                 if Ctx.Vars.Contains (C.Def_Node) then
                                    SE.Had_Prev := True;
                                    SE.Prev_Val := Ctx.Vars.Element (C.Def_Node);
                                 end if;
                                 Saved_D.Append (SE);
                                 Ctx.Vars.Include (C.Def_Node, VI);
                              end;
                           end if;
                        end;
                     end if;
                  end loop;
                  for C of Comps loop
                     if not C.Is_Disc and then not C.In_Variant then
                        Emit_Check_Access_Comp_Compat (Ctx, C);
                     end if;
                  end loop;
                  for SE of Saved_D loop
                     if SE.Had_Prev then
                        Ctx.Vars.Include (SE.Key, SE.Prev_Val);
                     else
                        Ctx.Vars.Exclude (SE.Key);
                     end if;
                  end loop;
               end;
            end if;
         end;
      end if;

      Res.Kind     := EK_Addr;
      Res.Reg      := To_Unbounded_String (Tmp_Ptr);
      Res.Pir_Type := To_Unbounded_String ("ptr");
      Res.Ada_Type := Rec_T;
      Res.Align    := Alloc_Al;
      return Res;
   end Emit_Record_Aggregate;

   -- =========================================================================
   -- Emit_Extension_Aggregate
   -- =========================================================================

   function Emit_Extension_Aggregate
     (Ctx         : in out Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec      : constant Node_Rec  := Get_Node (Node);
      Rec_T    : constant Node_Id   := (if Node_Valid (Target_Type) then Target_Type else Rec.Sem_Type);
      Rec_TI   : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
      Alloc_Sz : constant Positive  := (if Rec_TI.Byte_Size > 0 then Rec_TI.Byte_Size else 1);
      Alloc_Al : constant Positive  := Safe_Align (Rec_TI.Align);
      Tmp_Ptr  : constant String    := Next_Reg (Ctx.E, "eagg");
      Anc_Node : constant Node_Id   := Rec.C1;
      Anc_Type : Node_Id            := Nil_Node_Id;
      Is_Sub_M : Boolean            := False;
      Ext_Comps : Comp_Vecs.Vector;
      All_Comps : Comp_Vecs.Vector;
      Res      : Expr_Val;
   begin
      Emit_Entry_Alloca (Ctx.E, Tmp_Ptr & " = alloca.ptr " & Img (Alloc_Sz) & ", align " & Img (Alloc_Al));
      Emit_Inst (Ctx.E, "memset " & Tmp_Ptr & ", 0, " & Img (Alloc_Sz) & ", align " & Img (Alloc_Al));

      -- Determine whether Ancestor_Part (C1) is a subtype mark or an expression
      if Node_Valid (Anc_Node) then
         declare
            AR    : constant Node_Rec := Get_Node (Anc_Node);
            A_Def : Node_Id           := AR.Sem_Def;
         begin
            if not Node_Valid (A_Def) and then AR.Expr_Kind = A_Selected_Component and then Node_Valid (AR.C2) then
               A_Def := Get_Node (AR.C2).Sem_Def;
            end if;
            if Node_Valid (A_Def) then
               declare
                  AD : constant Node_Id :=
                    (if Get_Node (A_Def).Elem_Kind = A_Defining_Name then Decl_Of_Def_Name (A_Def) else A_Def);
               begin
                  if Node_Valid (AD) and then Get_Node (AD).Decl_Kind in Asis.A_Type_Declaration | A_Subtype_Declaration then
                     Is_Sub_M := True;
                     Anc_Type := AD;
                  end if;
               end;
            end if;

            if Is_Sub_M then
               Emit_Default_Init (Ctx, Tmp_Ptr, Anc_Type, Activate_Tasks => False);
            else
               declare
                  Anc_Val : constant Expr_Val := Emit_Expr (Ctx, Anc_Node);
               begin
                  Anc_Type := (if Node_Valid (Anc_Val.Ada_Type) then Anc_Val.Ada_Type else AR.Sem_Type);
                  Emit_Copy_Composite (Ctx, Tmp_Ptr, Anc_Val, Anc_Type, Is_Assign => False);
               end;
            end if;
         end;
      end if;

      -- Overwrite _tag at offset 0 with the derived type's tag descriptor
      Emit_Store_Tag (Ctx, Tmp_Ptr, Rec_T);

      -- Populate extension components (L1 is empty for `with null record`)
      if List_Length (Rec.L1) > 0 then
         Collect_Record_Components (Ctx, Rec_T, Ext_Comps, Stop_At => Anc_Type);
         Collect_Record_Components (Ctx, Rec_T, All_Comps);
         Populate_Record_Assocs (Ctx, Tmp_Ptr, Rec_T, Rec.L1, Ext_Comps, All_Comps);
      end if;

      Res.Kind     := EK_Addr;
      Res.Reg      := To_Unbounded_String (Tmp_Ptr);
      Res.Pir_Type := To_Unbounded_String ("ptr");
      Res.Ada_Type := Rec_T;
      Res.Align    := Alloc_Al;
      return Res;
   end Emit_Extension_Aggregate;

   -- =========================================================================
   -- Emit_Allocator
   -- =========================================================================

   function Emit_Allocator
     (Ctx         : in out Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Acc_T    : constant Node_Id  := (if Node_Valid (Target_Type) then Target_Type else Rec.Sem_Type);
      Des_T    : constant Node_Id  := (if Node_Valid (Acc_T) and then Is_Access (Acc_T) then Designated_Type (Acc_T) else Nil_Node_Id);
      Des_Is_Uncon_Arr : constant Boolean :=
        Node_Valid (Des_T)
        and then (Get_Type_Info (Ctx, Des_T).Kind = TK_Unconstrained_Array
                  or else (Is_Unconstrained (Des_T) and then Is_Array (Des_T)));
      Res      : Expr_Val;

      -- RM 9.3(2)-(3): Temporarily bind Ctx.Cur_Master_Reg to the master of
      -- the access type Acc_T (NOT the enclosing subprogram/block executing `new`).
      procedure Enter_Acc_Master (Saved : out Unbounded_String) is
         Acc_Decl : constant Node_Id :=
           (if Node_Valid (Acc_T) then Full_Type_Decl (Base_Type_Decl (Acc_T)) else Nil_Node_Id);
      begin
         Saved := Ctx.Cur_Master_Reg;
         if Node_Valid (Acc_Decl) and then Ctx.Vars.Contains (Acc_Decl)
           and then Ctx.Vars.Element (Acc_Decl).Kind = VK_Global_Ptr
         then
            declare
               MSym : constant String := To_String (Ctx.Vars.Element (Acc_Decl).Pir_Name);
               MA   : constant String := Next_Reg (Ctx.E, "ama");
               MV   : constant String := Next_Reg (Ctx.E, "amv");
            begin
               if MSym'Length > 0 then
                  Emit_Inst (Ctx.E, MA & " = addr " & MSym);
                  Emit_Inst (Ctx.E, MV & " = load.ptr " & MA & ", align 8");
                  Ctx.Cur_Master_Reg := To_Unbounded_String (MV);
               end if;
            end;
         elsif Node_Valid (Acc_Decl) and then Is_Access_To_Object (Acc_Decl) then
            -- Library-level access type: tasks depend on the environment master
            Ctx.Cur_Master_Reg := Null_Unbounded_String;
         end if;
      end Enter_Acc_Master;

      procedure Emit_Default_Init_Array_Loop
        (Base_Ptr     : String;
         Tot_Elems    : String;
         Elem_T       : Node_Id;
         Elem_TI      : Type_Info;
         Act_Tasks    : Boolean;
         Skip_Fin_Reg : Boolean := False)
      is
         IV_Slot : constant String := Next_Reg (Ctx.E, "daiv");
         Hdr_L   : constant String := Next_Label (Ctx.E, "dain_h");
         Bdy_L   : constant String := Next_Label (Ctx.E, "dain_b");
         End_L   : constant String := Next_Label (Ctx.E, "dain_e");
         Cur_I   : constant String := Next_Reg (Ctx.E, "dai");
         Cond    : constant String := Next_Reg (Ctx.E, "dac");
         Nxt_I   : constant String := Next_Reg (Ctx.E, "dani");
      begin
         if not Type_Needs_Default_Init (Ctx, Elem_T) then
            return;
         end if;
         Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
         Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & Hdr_L);

         Emit_Label (Ctx.E, Hdr_L);
         Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
         Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & Tot_Elems);
         Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);

         Emit_Label (Ctx.E, Bdy_L);
         declare
            EP : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, Base_Ptr, Cur_I);
         begin
            Emit_Default_Init (Ctx, EP, Elem_T, Activate_Tasks => Act_Tasks, Skip_Fin_Reg => Skip_Fin_Reg);
         end;
         Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
         Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & Hdr_L);

         Emit_Label (Ctx.E, End_L);
      end Emit_Default_Init_Array_Loop;
   begin
      Res.Kind     := EK_Scalar;
      Res.Pir_Type := To_Unbounded_String ("ptr");
      Res.Ada_Type := Acc_T;
      Res.Align    := 8;

      if Rec.Expr_Kind = An_Allocation_From_Qualified_Expression then
         -- new Subtype_Mark'(Expr)
         declare
            Qual     : constant Node_Id  := Rec.C1;
            QR       : constant Node_Rec := Get_Node (Qual);
            Alloc_T  : Node_Id           := QR.Sem_Type;
         begin
            if not Node_Valid (Alloc_T) and then Node_Valid (QR.C1) then
               declare
                  MR : constant Node_Rec := Get_Node (QR.C1);
               begin
                  if Node_Valid (MR.Sem_Type) then
                     Alloc_T := MR.Sem_Type;
                  elsif Node_Valid (MR.Sem_Def) then
                     Alloc_T := Decl_Of_Def_Name (MR.Sem_Def);
                  end if;
               end;
            end if;
            if not Node_Valid (Alloc_T) then
               Alloc_T := Des_T;
            end if;

            declare
               Alloc_TI : constant Type_Info := Get_Type_Info (Ctx, Alloc_T);
               Init_Val : constant Expr_Val  :=
                 (if QR.Elem_Kind = An_Expression and then QR.Expr_Kind = A_Qualified_Expression
                  then Emit_Expr (Ctx, Qual, Alloc_T)
                  else Emit_Expr (Ctx, QR.C2, Alloc_T));
            begin
               if Des_Is_Uncon_Arr or else Alloc_TI.Kind = TK_Unconstrained_Array then
                  -- Heap-allocate array data + pack @__ada_arr_desc
                  declare
                     ND       : constant Positive :=
                       (if Init_Val.NDims > 0 then Init_Val.NDims
                        elsif Alloc_TI.NDims > 0 then Alloc_TI.NDims
                        else 1);
                     Elem_T   : constant Node_Id   := Array_Component_Type (Alloc_T);
                     Elem_TI  : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                     Elem_Sz  : constant Natural   := Elem_Storage_Size (Elem_TI);
                     Elem_Al  : constant Positive  := Safe_Align (Elem_Storage_Align (Elem_TI));
                     Firsts   : Str_Array;
                     Lasts    : Str_Array;
                     Tot_E    : Unbounded_String;
                     Tot_B    : Unbounded_String;
                     Alloc_Sz : constant String    := Next_Reg (Ctx.E, "hsz");
                     Data_Ptr : Unbounded_String;
                     Desc_Ptr : Unbounded_String;
                  begin
                     for D in 1 .. ND loop
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Init_Val, D, Firsts (D), Lasts (D));
                     end loop;
                     A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                     Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", " & Img (Elem_Al), "ptr", Data_Ptr);
                     if Has_Controlled_Parts (Ctx, Elem_T) then
                        Emit_Copy_Composite (Ctx, To_String (Data_Ptr), Init_Val, Alloc_T, Is_Assign => False, Register_Fin => False);
                     else
                        Emit_Guarded_Memmove (Ctx, To_String (Data_Ptr), To_String (Init_Val.Reg), To_String (Tot_B), Elem_Al);
                     end if;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Img (Arr_Desc_Size) & ", 8", "ptr", Desc_Ptr);
                     A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, To_String (Desc_Ptr), To_String (Data_Ptr), Firsts, Lasts, ND);
                     if Has_Controlled_Parts (Ctx, Elem_T) then
                        Register_Heap_Finalizer (Ctx, Acc_T, To_String (Desc_Ptr), Alloc_T);
                     end if;
                     Res.Reg := Desc_Ptr;
                     return Res;
                  end;

               elsif Alloc_TI.Kind = TK_Class_Wide or else Is_Class_Wide (Alloc_T) then
                  declare
                     Obj_Tag  : constant String := Next_Reg (Ctx.E, "htag");
                     Dyn_Sz   : Unbounded_String;
                     Alloc_Sz : constant String := Next_Reg (Ctx.E, "hsz");
                     Heap_Ptr : Unbounded_String;
                  begin
                     Emit_Inst (Ctx.E, Obj_Tag & " = load.ptr " & To_String (Init_Val.Reg) & ", align 8");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_tag_size", Obj_Tag, "i64", Dyn_Sz, Nounwind => True);
                     Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Dyn_Sz) & ", 8");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", 8", "ptr", Heap_Ptr);
                     Emit_Copy_Composite (Ctx, To_String (Heap_Ptr), Init_Val, Alloc_T, Is_Assign => False, Register_Fin => False);
                     if Has_Controlled_Parts (Ctx, Alloc_T) then
                        Register_Heap_Finalizer (Ctx, Acc_T, To_String (Heap_Ptr), Alloc_T);
                     end if;
                     Res.Reg := Heap_Ptr;
                     return Res;
                  end;

               else
                  declare
                     Sz       : constant Positive := (if Alloc_TI.Byte_Size > 0 then Alloc_TI.Byte_Size else 1);
                     Al       : constant Positive := Safe_Align (Alloc_TI.Align);
                     Heap_Ptr : Unbounded_String;
                  begin
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Img (Sz) & ", " & Img (Al), "ptr", Heap_Ptr);
                     if Alloc_TI.Kind = TK_Scalar then
                        declare
                           Conv_R    : constant String :=
                             Emit_Typed_Scalar_Convert
                               (Ctx         => Ctx,
                                Val_Reg     => To_String (Init_Val.Reg),
                                Src_Type    => Init_Val.Ada_Type,
                                Src_Pir     => To_String (Init_Val.Pir_Type),
                                Dst_Type    => Alloc_T,
                                Dst_Pir     => To_String (Alloc_TI.Pir_Type),
                                Check_Range => Ctx.Enable_Checks);
                           Store_Pir : constant String := Elem_Storage_Pir_Type (Ctx, Alloc_TI);
                           Final_R   : Unbounded_String := To_Unbounded_String (Conv_R);
                        begin
                           if Store_Pir /= To_String (Alloc_TI.Pir_Type) then
                              Final_R := To_Unbounded_String
                                (Emit_Int_Convert (Ctx, Conv_R, To_String (Alloc_TI.Pir_Type), Store_Pir, Alloc_TI.Is_Unsigned));
                           end if;
                           Emit_Inst (Ctx.E, "store." & Store_Pir & " " & To_String (Final_R) & ", " & To_String (Heap_Ptr) & ", align " & Img (Al));
                        end;
                     else
                        Emit_Copy_Composite (Ctx, To_String (Heap_Ptr), Init_Val, Alloc_T, Is_Assign => False, Register_Fin => False);
                        if Alloc_TI.Is_Tagged or else Is_Tagged (Alloc_T) then
                           Emit_Store_Tag (Ctx, To_String (Heap_Ptr), Alloc_T);
                        end if;
                        if Has_Controlled_Parts (Ctx, Alloc_T) then
                           Register_Heap_Finalizer (Ctx, Acc_T, To_String (Heap_Ptr), Alloc_T);
                        end if;
                     end if;
                     Res.Reg := Heap_Ptr;
                     return Res;
                  end;
               end if;
            end;
         end;

      else
         -- An_Allocation_From_Subtype: new Subtype_Indication
         declare
            Sub_Ind : constant Node_Id  := Rec.C1;
            SR      : constant Node_Rec := Get_Node (Sub_Ind);
            Alloc_T : Node_Id           := SR.Sem_Type;
            Constr  : constant Node_Id  := SR.C2;
         begin
            if not Node_Valid (Alloc_T) and then Node_Valid (SR.C1) then
               declare
                  MR : constant Node_Rec := Get_Node (SR.C1);
               begin
                  if Node_Valid (MR.Sem_Type) then
                     Alloc_T := MR.Sem_Type;
                  elsif Node_Valid (MR.Sem_Def) then
                     Alloc_T := Decl_Of_Def_Name (MR.Sem_Def);
                  elsif MR.Expr_Kind = A_Selected_Component
                    and then Node_Valid (MR.C2)
                    and then Node_Valid (Get_Node (MR.C2).Sem_Def)
                  then
                     Alloc_T := Decl_Of_Def_Name (Get_Node (MR.C2).Sem_Def);
                  end if;
               end;
            end if;
            if not Node_Valid (Alloc_T) then
               Alloc_T := Des_T;
            end if;

            declare
               Alloc_TI : constant Type_Info := Get_Type_Info (Ctx, Alloc_T);
            begin
               -- Unconstrained or constrained array allocation
               if Des_Is_Uncon_Arr
                 or else Alloc_TI.Kind = TK_Unconstrained_Array
                 or else (Node_Valid (Constr) and then Get_Node (Constr).Constraint_Kind = An_Index_Constraint)
               then
                  declare
                     Has_IC  : constant Boolean :=
                       Node_Valid (Constr) and then Get_Node (Constr).Constraint_Kind = An_Index_Constraint;
                     ND      : constant Positive :=
                       (if Has_IC then List_Length (Get_Node (Constr).L1)
                        elsif Alloc_TI.NDims > 0 then Alloc_TI.NDims
                        else 1);
                     Elem_T  : constant Node_Id   := Array_Component_Type (Alloc_T);
                     Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                     Elem_Sz : constant Natural   := Elem_Storage_Size (Elem_TI);
                     Elem_Al : constant Positive  := Safe_Align (Elem_Storage_Align (Elem_TI));
                     Firsts  : Str_Array;
                     Lasts   : Str_Array;
                     Tot_E   : Unbounded_String;
                     Tot_B   : Unbounded_String;
                     Alloc_Sz : constant String := Next_Reg (Ctx.E, "hasz");
                     Data_Ptr : Unbounded_String;
                  begin
                     for D in 1 .. ND loop
                        if Has_IC then
                           declare
                              Rng : constant Node_Id := List_Item (Get_Node (Constr).L1, D);
                              Pir_T, Lo_R, Hi_R : Unbounded_String;
                              Idx_T : constant Node_Id := Array_Index_Type (Alloc_T, D);
                              Is_U  : constant Boolean :=
                                (if Node_Valid (Idx_T) then Get_Type_Info (Ctx, Idx_T).Is_Unsigned else False);
                           begin
                              Emit_Discrete_Range (Ctx, Rng, Pir_T, Lo_R, Hi_R);
                              Firsts (D) := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Is_U));
                              Lasts (D)  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Is_U));
                              -- RM 4.8(10), 3.6.1(7): Check non-null allocator index bounds against index subtype
                              -- BEFORE allocating heap storage!
                              if Ctx.Enable_Checks and then Node_Valid (Idx_T)
                                and then Length (Lo_R) > 0 and then Length (Hi_R) > 0
                              then
                                 declare
                                    Non_Null : constant String := Next_Reg (Ctx.E, "alnn");
                                    Chk_L    : constant String := Next_Label (Ctx.E, "al_chk");
                                    Dn_L     : constant String := Next_Label (Ctx.E, "al_dn");
                                 begin
                                    if Is_U then
                                       Emit_Inst (Ctx.E, Non_Null & " = cmp_le_u.i64 " & To_String (Firsts (D)) & ", " & To_String (Lasts (D)));
                                    else
                                       Emit_Inst (Ctx.E, Non_Null & " = cmp_le_s.i64 " & To_String (Firsts (D)) & ", " & To_String (Lasts (D)));
                                    end if;
                                    Emit_Term (Ctx.E, "br " & Non_Null & ", " & Chk_L & ", " & Dn_L);
                                    Emit_Label (Ctx.E, Chk_L);
                                    Emit_Range_Check (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T);
                                    Emit_Range_Check (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T);
                                    Emit_Term (Ctx.E, "jmp " & Dn_L);
                                    Emit_Label (Ctx.E, Dn_L);
                                 end;
                              end if;
                           end;
                        else
                           declare
                              Dummy : Expr_Val;
                           begin
                              Dummy.Ada_Type := Alloc_T;
                              Dummy.NDims    := ND;
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                           end;
                        end if;
                     end loop;

                     A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                     Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", " & Img (Elem_Al), "ptr", Data_Ptr);
                     Emit_Guarded_Memset_Zero (Ctx, To_String (Data_Ptr), To_String (Tot_B), Elem_Al);
                     declare
                        Saved_M : Unbounded_String;
                     begin
                        Enter_Acc_Master (Saved_M);
                        Emit_Default_Init_Array_Loop
                          (To_String (Data_Ptr), To_String (Tot_E), Elem_T, Elem_TI, Act_Tasks => True, Skip_Fin_Reg => True);
                        Ctx.Cur_Master_Reg := Saved_M;
                     end;

                     if Des_Is_Uncon_Arr then
                        declare
                           Desc_Ptr : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Img (Arr_Desc_Size) & ", 8", "ptr", Desc_Ptr);
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, To_String (Desc_Ptr), To_String (Data_Ptr), Firsts, Lasts, ND);
                           if Has_Controlled_Parts (Ctx, Elem_T) then
                              Register_Heap_Finalizer (Ctx, Acc_T, To_String (Desc_Ptr), Alloc_T);
                           end if;
                           Res.Reg := Desc_Ptr;
                           return Res;
                        end;
                     else
                        if Has_Controlled_Parts (Ctx, Elem_T) then
                           Register_Heap_Finalizer (Ctx, Acc_T, To_String (Data_Ptr), Alloc_T);
                        end if;
                        Res.Reg := Data_Ptr;
                        return Res;
                     end if;
                  end;

               elsif Alloc_TI.Kind = TK_Task or else Is_Task_Type (Alloc_T) then
                  declare
                     Heap_Ptr : Unbounded_String;
                     Saved_M  : Unbounded_String;
                     TH       : Unbounded_String;
                  begin
                     Enter_Acc_Master (Saved_M);
                     TH := To_Unbounded_String (A95_CG_Stmt.Conc.Emit_Create_Task (Ctx, Alloc_T, Activate_Now => True));
                     Ctx.Cur_Master_Reg := Saved_M;
                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", "8, 8", "ptr", Heap_Ptr);
                     Emit_Inst (Ctx.E, "store.ptr " & To_String (TH) & ", " & To_String (Heap_Ptr) & ", align 8");
                     Res.Reg := Heap_Ptr;
                     return Res;
                  end;

               else
                  declare
                     Sz       : constant Positive := (if Alloc_TI.Byte_Size > 0 then Alloc_TI.Byte_Size else 1);
                     Al       : constant Positive := Safe_Align (Alloc_TI.Align);
                     Heap_Ptr : Unbounded_String;
                     Has_DC   : constant Boolean :=
                       Node_Valid (Constr) and then Get_Node (Constr).Constraint_Kind = A_Discriminant_Constraint;

                     type Pre_Disc_Val is record
                        D_Idx   : Positive := 1;
                        Val_Reg : Unbounded_String;
                        Val64   : Unbounded_String;
                     end record;
                     package Pre_Disc_Vecs is new Ada.Containers.Vectors (Positive, Pre_Disc_Val);
                     DComps    : Comp_Vecs.Vector;
                     Pre_Discs : Pre_Disc_Vecs.Vector;
                  begin
                     -- RM 4.8(10): Evaluate explicit discriminant constraints and verify them
                     -- against any access-type discriminant constraint BEFORE allocating heap storage!
                     if Has_DC then
                        declare
                           Comps   : Comp_Vecs.Vector;
                           Assocs  : constant List_Slice := Get_Node (Constr).L1;
                           Pos_Idx : Natural := 0;

                           function Find_Disc_By_Name (Sel_N : Node_Id) return Natural is
                              SR   : constant Node_Rec := Get_Node (Sel_N);
                              SDef : constant Node_Id  := SR.Sem_Def;
                              SNm  : constant String   := To_Lower (Name_Text (SR.Name));
                           begin
                              if Node_Valid (SDef) then
                                 for K in 1 .. Natural (DComps.Length) loop
                                    if DComps.Element (K).Def_Node = SDef or else DComps.Element (K).Decl_Node = SDef then
                                       return K;
                                    end if;
                                 end loop;
                              end if;
                              for K in 1 .. Natural (DComps.Length) loop
                                 if Node_Valid (DComps.Element (K).Def_Node)
                                   and then To_Lower (Name_Text (Get_Node (DComps.Element (K).Def_Node).Name)) = SNm
                                 then
                                    return K;
                                 end if;
                              end loop;
                              return 0;
                           end Find_Disc_By_Name;

                           procedure Eval_Pre_Disc (D_Idx : Positive; Expr_N : Node_Id) is
                              DC   : constant Comp_Entry := DComps.Element (D_Idx);
                              DTI  : constant Type_Info  := Get_Type_Info (Ctx, DC.Comp_Type);
                              EV   : constant Expr_Val   := Emit_Expr (Ctx, Expr_N, DC.Comp_Type);
                              CV   : constant String     := Emit_Typed_Scalar_Convert
                                (Ctx         => Ctx,
                                 Val_Reg     => To_String (EV.Reg),
                                 Src_Type    => EV.Ada_Type,
                                 Src_Pir     => To_String (EV.Pir_Type),
                                 Dst_Type    => DC.Comp_Type,
                                 Dst_Pir     => To_String (DTI.Pir_Type),
                                 Check_Range => Ctx.Enable_Checks);
                              V64  : constant String     :=
                                Emit_Widen_To_I64 (Ctx, CV, To_String (DTI.Pir_Type), DTI.Is_Unsigned);
                           begin
                              Pre_Discs.Append ((D_Idx   => D_Idx,
                                                 Val_Reg => To_Unbounded_String (CV),
                                                 Val64   => To_Unbounded_String (V64)));
                           end Eval_Pre_Disc;
                        begin
                           Collect_Record_Components (Ctx, Alloc_T, Comps);
                           for C of Comps loop
                              if C.Is_Disc then
                                 DComps.Append (C);
                              end if;
                           end loop;

                           for I in 1 .. List_Length (Assocs) loop
                              declare
                                 As_N : constant Node_Id  := List_Item (Assocs, I);
                                 As_R : constant Node_Rec := Get_Node (As_N);
                                 CLen : constant Natural  := List_Length (As_R.L1);
                              begin
                                 if CLen = 0 then
                                    Pos_Idx := Pos_Idx + 1;
                                    if Pos_Idx <= Natural (DComps.Length) then
                                       Eval_Pre_Disc (Pos_Idx, As_R.C2);
                                    end if;
                                 else
                                    for J in 1 .. CLen loop
                                       declare
                                          DI : constant Natural := Find_Disc_By_Name (List_Item (As_R.L1, J));
                                       begin
                                          if DI > 0 then
                                             Eval_Pre_Disc (DI, As_R.C2);
                                          end if;
                                       end;
                                    end loop;
                                 end if;
                              end;
                           end loop;

                           -- Pre-allocation check against access type's own discriminant constraint (RM 4.8(10))
                           if Ctx.Enable_Checks and then Node_Valid (Acc_T) and then not Pre_Discs.Is_Empty then
                              declare
                                 Acc_DC : Node_Id := Nil_Node_Id;
                                 AR_T   : constant Node_Rec := Get_Node (Acc_T);
                              begin
                                 if AR_T.Elem_Kind = A_Definition and then AR_T.Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (AR_T.C2)
                                   and then Get_Node (AR_T.C2).Constraint_Kind = A_Discriminant_Constraint
                                 then
                                    Acc_DC := AR_T.C2;
                                 elsif AR_T.Elem_Kind = A_Declaration and then AR_T.Decl_Kind = A_Subtype_Declaration
                                   and then Node_Valid (AR_T.C2)
                                   and then Get_Node (AR_T.C2).Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (Get_Node (AR_T.C2).C2)
                                   and then Get_Node (Get_Node (AR_T.C2).C2).Constraint_Kind = A_Discriminant_Constraint
                                 then
                                    Acc_DC := Get_Node (AR_T.C2).C2;
                                 elsif AR_T.Elem_Kind = A_Declaration and then AR_T.Decl_Kind = An_Ordinary_Type_Declaration
                                   and then Node_Valid (AR_T.C2)
                                   and then Get_Node (AR_T.C2).Elem_Kind = A_Definition
                                   and then Get_Node (AR_T.C2).Def_Kind = A_Type_Definition
                                   and then Get_Node (AR_T.C2).Type_Kind = An_Access_Type_Definition
                                   and then Node_Valid (Get_Node (AR_T.C2).C1)
                                   and then Get_Node (Get_Node (AR_T.C2).C1).Def_Kind = A_Subtype_Indication
                                   and then Node_Valid (Get_Node (Get_Node (AR_T.C2).C1).C2)
                                   and then Get_Node (Get_Node (Get_Node (AR_T.C2).C1).C2).Constraint_Kind = A_Discriminant_Constraint
                                 then
                                    Acc_DC := Get_Node (Get_Node (AR_T.C2).C1).C2;
                                 end if;

                                 if Node_Valid (Acc_DC) then
                                    declare
                                       AL : constant List_Slice := Get_Node (Acc_DC).L1;
                                    begin
                                       for K in 1 .. List_Length (AL) loop
                                          declare
                                             AA_N   : constant Node_Id  := List_Item (AL, K);
                                             AAR    : constant Node_Rec := Get_Node (AA_N);
                                             AExpr  : constant Node_Id  := (if AAR.Elem_Kind = An_Association then AAR.C2 else AA_N);
                                             AD_Idx : Natural := 0;
                                          begin
                                             if AAR.Elem_Kind = An_Association and then List_Length (AAR.L1) >= 1 then
                                                AD_Idx := Find_Disc_By_Name (List_Item (AAR.L1, 1));
                                             elsif AAR.Elem_Kind = An_Association and then Node_Valid (AAR.C1) then
                                                AD_Idx := Find_Disc_By_Name (AAR.C1);
                                             elsif K <= Natural (DComps.Length) then
                                                AD_Idx := K;
                                             end if;
                                             if AD_Idx > 0 then
                                                for PD of Pre_Discs loop
                                                   if PD.D_Idx = AD_Idx then
                                                      declare
                                                         Exp64 : Unbounded_String;
                                                         Neq   : constant String := Next_Reg (Ctx.E, "aldc");
                                                      begin
                                                         if Ctx.Dyn_Sub_Lo.Contains (AA_N) then
                                                            Exp64 := Ctx.Dyn_Sub_Lo.Element (AA_N);
                                                         else
                                                            declare
                                                               DC  : constant Comp_Entry := DComps.Element (AD_Idx);
                                                               DTI : constant Type_Info  := Get_Type_Info (Ctx, DC.Comp_Type);
                                                               EV  : constant Expr_Val   := Emit_Expr (Ctx, AExpr, DC.Comp_Type);
                                                            begin
                                                               Exp64 := To_Unbounded_String
                                                                 (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), DTI.Is_Unsigned));
                                                            end;
                                                         end if;
                                                         Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (PD.Val64) & ", " & To_String (Exp64));
                                                         Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                                      end;
                                                      exit;
                                                   end if;
                                                end loop;
                                             end if;
                                          end;
                                       end loop;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;

                     Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Img (Sz) & ", " & Img (Al), "ptr", Heap_Ptr);
                     Emit_Inst (Ctx.E, "memset " & To_String (Heap_Ptr) & ", 0, " & Img (Sz) & ", align " & Img (Al));

                     -- Store already-evaluated discriminants BEFORE default-init (so variant & disc-dep arrays see them!)
                     if Has_DC then
                        for PD of Pre_Discs loop
                           declare
                              DC      : constant Comp_Entry := DComps.Element (PD.D_Idx);
                              DTI     : constant Type_Info  := Get_Type_Info (Ctx, DC.Comp_Type);
                              Found_F : Boolean;
                              FE      : Field_Entry;
                           begin
                              Lookup_Field (Ctx, Alloc_T, DC.Def_Node, Found_F, FE);
                              if Found_F then
                                 Emit_Store_Scalar_Field
                                   (Ctx, Emit_Field_Addr (Ctx, To_String (Heap_Ptr), FE.Byte_Offset),
                                    FE, To_String (PD.Val_Reg), DTI);
                              end if;
                           end;
                        end loop;
                     end if;

                     if Alloc_TI.Kind /= TK_Scalar then
                        declare
                           Saved_M : Unbounded_String;
                        begin
                           Enter_Acc_Master (Saved_M);
                           Emit_Default_Init_Impl
                             (Ctx            => Ctx,
                              Dst_Ptr        => To_String (Heap_Ptr),
                              Dst_Type       => Alloc_T,
                              Activate_Tasks => True,
                              Skip_Fin_Reg   => True,
                              Skip_Discs     => Has_DC);
                           Ctx.Cur_Master_Reg := Saved_M;
                        end;
                     end if;

                     if Has_Controlled_Parts (Ctx, Alloc_T) then
                        Register_Heap_Finalizer (Ctx, Acc_T, To_String (Heap_Ptr), Alloc_T);
                     end if;

                     Res.Reg := Heap_Ptr;
                     return Res;
                  end;
               end if;
            end;
         end;
      end if;
   end Emit_Allocator;

   -- =========================================================================
   -- Emit_Default_Init
   -- =========================================================================

   procedure Emit_Default_Init_Impl
     (Ctx            : in out Context;
      Dst_Ptr        : String;
      Dst_Type       : Node_Id;
      Activate_Tasks : Boolean;
      Skip_Fin_Reg   : Boolean;
      Skip_Discs     : Boolean)
   is
      TI : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
   begin
      if not Node_Valid (Dst_Type) then
         return;
      end if;

      -- 1. Access type -> null
      if TI.Kind = TK_Scalar then
         if Is_Access (Dst_Type) then
            if Is_Access_To_Subprogram (Dst_Type) then
               Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, 16, align 8");
            else
               Emit_Inst (Ctx.E, "store.ptr null, " & Dst_Ptr & ", align 8");
            end if;
         end if;
         return;
      end if;

      -- 2. Fat subprogram pointer -> zero
      if TI.Kind = TK_Fat_Subp then
         Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, 16, align 8");
         return;
      end if;

      -- 3. Protected object
      if TI.Kind = TK_Protected or else Is_Protected_Type (Dst_Type) then
         A95_CG_Stmt.Conc.Emit_Init_Protected (Ctx, Dst_Ptr, Dst_Type);
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Dst_Type, Comps);
            for C of Comps loop
               if Node_Valid (C.Default_Expr) then
                  Store_Expr_Into_Component (Ctx, Dst_Ptr, Dst_Type, C, C.Default_Expr);
               elsif Type_Needs_Default_Init (Ctx, C.Comp_Type) then
                  declare
                     Found    : Boolean;
                     FE       : Field_Entry;
                     Comp_Sub : constant Node_Id := Component_Subtype_Indication (C);
                     Init_T   : constant Node_Id :=
                       (if Node_Valid (Comp_Sub)
                           and then Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Discriminant_Constraint
                        then Comp_Sub
                        else C.Comp_Type);
                  begin
                     Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                     if Found then
                        Emit_Default_Init (Ctx, Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset), Init_T, Activate_Tasks, Skip_Fin_Reg);
                     end if;
                  end;
               end if;
            end loop;
         end;
         return;
      end if;

      -- 4. Task object
      if TI.Kind = TK_Task or else Is_Task_Type (Dst_Type) then
         declare
            TH : constant String := A95_CG_Stmt.Conc.Emit_Create_Task (Ctx, Dst_Type, Activate_Now => Activate_Tasks);
         begin
            Emit_Inst (Ctx.E, "store.ptr " & TH & ", " & Dst_Ptr & ", align 8");
         end;
         return;
      end if;

      -- 5. Record / Tagged Record / Controlled Record
      if TI.Kind = TK_Record or else Is_Record (Dst_Type) then
         if TI.Is_Tagged or else Is_Tagged (Dst_Type) then
            Emit_Store_Tag (Ctx, Dst_Ptr, Dst_Type);
         end if;

         declare
            Comps : Comp_Vecs.Vector;

            -- Check if component has an inline discriminant-dependent / dynamic array constraint
            procedure Init_Dyn_Arr_Component (C : Comp_Entry; F_Ptr : String) is
               CR      : constant Node_Rec  := Get_Node (C.Decl_Node);
               Comp_TI : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
               IC_Node : Node_Id            := Nil_Node_Id;
            begin
               if Node_Valid (CR.C1) then
                  declare
                     C1R : constant Node_Rec := Get_Node (CR.C1);
                     Sub : Node_Id           := CR.C1;
                  begin
                     if C1R.Def_Kind = A_Component_Definition and then Node_Valid (C1R.C1) then
                        Sub := C1R.C1;
                     end if;
                     if Node_Valid (Sub) and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (Sub).C2)
                       and then Get_Node (Get_Node (Sub).C2).Constraint_Kind = An_Index_Constraint
                     then
                        IC_Node := Get_Node (Sub).C2;
                     end if;
                  end;
               end if;
               if not Node_Valid (IC_Node) then
                  declare
                     CTR : constant Node_Rec := Get_Node (C.Comp_Type);
                  begin
                     if CTR.Decl_Kind = A_Subtype_Declaration
                       and then Node_Valid (CTR.C2)
                       and then Get_Node (CTR.C2).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (CTR.C2).C2)
                       and then Get_Node (Get_Node (CTR.C2).C2).Constraint_Kind = An_Index_Constraint
                     then
                        IC_Node := Get_Node (CTR.C2).C2;
                     elsif CTR.Def_Kind = A_Subtype_Indication
                       and then Node_Valid (CTR.C2)
                       and then Get_Node (CTR.C2).Constraint_Kind = An_Index_Constraint
                     then
                        IC_Node := CTR.C2;
                     end if;
                  end;
               end if;

               declare
                  Has_IC   : constant Boolean  := Node_Valid (IC_Node);
                  ND       : constant Positive :=
                    (if Has_IC and then List_Length (Get_Node (IC_Node).L1) > 0
                     then List_Length (Get_Node (IC_Node).L1)
                     elsif Comp_TI.NDims > 0 then Comp_TI.NDims
                     else 1);
                  Elem_T   : constant Node_Id   := Array_Component_Type (C.Comp_Type);
                  Elem_TI  : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                  Elem_Sz  : constant Natural   := Elem_Storage_Size (Elem_TI);
                  Elem_Al  : constant Positive  := Safe_Align (Elem_Storage_Align (Elem_TI));
                  Firsts   : Str_Array;
                  Lasts    : Str_Array;
                  Tot_E    : Unbounded_String;
                  Tot_B    : Unbounded_String;
                  Alloc_Sz : constant String := Next_Reg (Ctx.E, "cdasz");
                  Data_Ptr : Unbounded_String;
               begin
                  for D in 1 .. ND loop
                     if Has_IC then
                        declare
                           Rng : constant Node_Id := List_Item (Get_Node (IC_Node).L1, D);
                           Pir_T, Lo_R, Hi_R : Unbounded_String;
                           Idx_T : constant Node_Id := Array_Index_Type (C.Comp_Type, D);
                           Is_U  : constant Boolean :=
                             (if Node_Valid (Idx_T) then Get_Type_Info (Ctx, Idx_T).Is_Unsigned else False);
                        begin
                           Emit_Discrete_Range (Ctx, Rng, Pir_T, Lo_R, Hi_R);
                           Firsts (D) := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Is_U));
                           Lasts (D)  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Is_U));
                           -- RM 3.7.2(3), 3.6.1(7): Non-null discriminant-dependent array component
                           -- bounds must belong to the array's index subtype!
                           if Ctx.Enable_Checks and then Node_Valid (Idx_T)
                             and then Length (Lo_R) > 0 and then Length (Hi_R) > 0
                           then
                              declare
                                 Non_Null : constant String := Next_Reg (Ctx.E, "cdann");
                                 Chk_L    : constant String := Next_Label (Ctx.E, "cda_ck");
                                 Dn_L     : constant String := Next_Label (Ctx.E, "cda_ok");
                              begin
                                 if Is_U then
                                    Emit_Inst (Ctx.E, Non_Null & " = cmp_le_u.i64 " & To_String (Firsts (D)) & ", " & To_String (Lasts (D)));
                                 else
                                    Emit_Inst (Ctx.E, Non_Null & " = cmp_le_s.i64 " & To_String (Firsts (D)) & ", " & To_String (Lasts (D)));
                                 end if;
                                 Emit_Term (Ctx.E, "br " & Non_Null & ", " & Chk_L & ", " & Dn_L);
                                 Emit_Label (Ctx.E, Chk_L);
                                 Emit_Range_Check (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T);
                                 Emit_Range_Check (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T);
                                 Emit_Term (Ctx.E, "jmp " & Dn_L);
                                 Emit_Label (Ctx.E, Dn_L);
                              end;
                           end if;
                        end;
                     else
                        declare
                           Dummy : Expr_Val;
                        begin
                           Dummy.Ada_Type := C.Comp_Type;
                           Dummy.NDims    := ND;
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                        end;
                     end if;
                  end loop;

                  A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                  Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", " & Img (Elem_Al), "ptr", Data_Ptr);
                  Emit_Guarded_Memset_Zero (Ctx, To_String (Data_Ptr), To_String (Tot_B), Elem_Al);
                  A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, F_Ptr, To_String (Data_Ptr), Firsts, Lasts, ND);

                  if Type_Needs_Default_Init (Ctx, Elem_T) then
                     declare
                        IV_Slot : constant String := Next_Reg (Ctx.E, "daiv");
                        Hdr_L   : constant String := Next_Label (Ctx.E, "dai_h");
                        Bdy_L   : constant String := Next_Label (Ctx.E, "dai_b");
                        End_L   : constant String := Next_Label (Ctx.E, "dai_e");
                        Cur_I   : constant String := Next_Reg (Ctx.E, "dai");
                        Cond    : constant String := Next_Reg (Ctx.E, "dac");
                        Nxt_I   : constant String := Next_Reg (Ctx.E, "dani");
                     begin
                        Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                        Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                        Emit_Term (Ctx.E, "jmp " & Hdr_L);
                        Emit_Label (Ctx.E, Hdr_L);
                        Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                        Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                        Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                        Emit_Label (Ctx.E, Bdy_L);
                        Emit_Default_Init (Ctx, Emit_Elem_Ptr (Ctx, Elem_TI, To_String (Data_Ptr), Cur_I), Elem_T, Activate_Tasks, Skip_Fin_Reg);
                        Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                        Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                        Emit_Term (Ctx.E, "jmp " & Hdr_L);
                        Emit_Label (Ctx.E, End_L);
                     end;
                  end if;
               end;
            end Init_Dyn_Arr_Component;

            procedure Init_Single_Comp (C : Comp_Entry) is
               Comp_TI : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
            begin
               if not C.Is_Disc then
                  Emit_Check_Access_Comp_Compat (Ctx, C);
               end if;
               if Node_Valid (C.Default_Expr) then
                  Store_Expr_Into_Component (Ctx, Dst_Ptr, Dst_Type, C, C.Default_Expr);
               elsif Comp_TI.Kind = TK_Unconstrained_Array
                 or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
               then
                  declare
                     Found : Boolean;
                     FE    : Field_Entry;
                  begin
                     Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                     if Found then
                        Init_Dyn_Arr_Component (C, Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset));
                     end if;
                  end;
               elsif Type_Needs_Default_Init (Ctx, C.Comp_Type) then
                  declare
                     Found    : Boolean;
                     FE       : Field_Entry;
                     Comp_Sub : constant Node_Id := Component_Subtype_Indication (C);
                     Init_T   : constant Node_Id :=
                       (if Node_Valid (Comp_Sub)
                           and then Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Discriminant_Constraint
                        then Comp_Sub
                        else C.Comp_Type);
                  begin
                     Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                     if Found then
                        Emit_Default_Init (Ctx, Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset), Init_T, Activate_Tasks, Skip_Fin_Reg);
                     end if;
                  end;
               end if;
            end Init_Single_Comp;

            procedure Init_Variant_Part (VP_Node : Node_Id; Owner_Rec : Node_Id) is
               VPR     : constant Node_Rec := Get_Node (VP_Node);
               D_Name  : constant Node_Id  := VPR.C1;
               D_Def   : Node_Id           := (if Node_Valid (D_Name) then Get_Node (D_Name).Sem_Def else Nil_Node_Id);
               D_Found : Boolean           := False;
               D_FE    : Field_Entry;
               D_Type  : Node_Id           := Nil_Node_Id;
               D_Val64 : Unbounded_String;
               VP_Done : constant String   := Next_Label (Ctx.E, "ivp_dn");
            begin
               if not Node_Valid (D_Def) and then Node_Valid (D_Name) then
                  declare
                     Nm : constant String := To_Lower (Name_Text (Get_Node (D_Name).Name));
                  begin
                     for C of Comps loop
                        if C.Is_Disc and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Nm then
                           D_Def  := C.Def_Node;
                           D_Type := C.Comp_Type;
                           exit;
                        end if;
                     end loop;
                  end;
               elsif Node_Valid (D_Def) then
                  D_Type := Get_Node (D_Def).Sem_Type;
               end if;

               Lookup_Field (Ctx, Dst_Type, D_Def, D_Found, D_FE);
               if not D_Found or else not Node_Valid (D_Type) then
                  return;
               end if;

               declare
                  D_TI : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                  DP   : constant String    := Emit_Field_Addr (Ctx, Dst_Ptr, D_FE.Byte_Offset);
                  Raw  : constant String    := Emit_Load_Scalar_Field (Ctx, DP, D_FE, D_TI, D_Type);
               begin
                  D_Val64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, To_String (D_TI.Pir_Type), D_TI.Is_Unsigned));
               end;

               for V in 1 .. List_Length (VPR.L1) loop
                  declare
                     Var_N   : constant Node_Id  := List_Item (VPR.L1, V);
                     Var_R   : constant Node_Rec := Get_Node (Var_N);
                     Match_R : Unbounded_String  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "ivm"));
                     Is_Oth  : Boolean           := False;
                     Do_Var  : constant String   := Next_Label (Ctx.E, "iv_do");
                     Nxt_Var : constant String   := Next_Label (Ctx.E, "iv_nx");
                  begin
                     for K in 1 .. List_Length (Var_R.L1) loop
                        declare
                           Ch  : constant Node_Id  := List_Item (Var_R.L1, K);
                           ChR : constant Node_Rec := Get_Node (Ch);
                        begin
                           if ChR.Def_Kind = An_Others_Choice then
                              Is_Oth := True;
                           elsif ChR.Elem_Kind = A_Definition then
                              declare
                                 Pir_T, Lo_R, Hi_R : Unbounded_String;
                                 D_Uns : constant Boolean := Get_Type_Info (Ctx, D_Type).Is_Unsigned;
                                 Lo64, Hi64 : Unbounded_String;
                                 Ge_R  : constant String := Next_Reg (Ctx.E, "ivge");
                                 Le_R  : constant String := Next_Reg (Ctx.E, "ivle");
                                 In_R  : constant String := Next_Reg (Ctx.E, "ivin");
                                 NM    : constant String := Next_Reg (Ctx.E, "ivm");
                              begin
                                 Emit_Discrete_Range (Ctx, Ch, Pir_T, Lo_R, Hi_R);
                                 Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), D_Uns));
                                 Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), D_Uns));
                                 Emit_Inst (Ctx.E, Ge_R & " = cmp_ge_s.i64 " & To_String (D_Val64) & ", " & To_String (Lo64));
                                 Emit_Inst (Ctx.E, Le_R & " = cmp_le_s.i64 " & To_String (D_Val64) & ", " & To_String (Hi64));
                                 Emit_Inst (Ctx.E, In_R & " = and.i8 " & Ge_R & ", " & Le_R);
                                 Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & In_R);
                                 Match_R := To_Unbounded_String (NM);
                              end;
                           else
                              declare
                                 CV  : constant Expr_Val := Emit_Expr (Ctx, Ch, D_Type);
                                 C64 : constant String   :=
                                   Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), Get_Type_Info (Ctx, D_Type).Is_Unsigned);
                                 Eq  : constant String   := Next_Reg (Ctx.E, "iveq");
                                 NM  : constant String   := Next_Reg (Ctx.E, "ivm");
                              begin
                                 Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & To_String (D_Val64) & ", " & C64);
                                 Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & Eq);
                                 Match_R := To_Unbounded_String (NM);
                              end;
                           end if;
                        end;
                     end loop;

                     if Is_Oth then
                        Emit_Term (Ctx.E, "jmp " & Do_Var);
                     else
                        Emit_Term (Ctx.E, "br " & To_String (Match_R) & ", " & Do_Var & ", " & Nxt_Var);
                     end if;

                     Emit_Label (Ctx.E, Do_Var);
                     for J in 1 .. List_Length (Var_R.L2) loop
                        declare
                           It : constant Node_Id  := List_Item (Var_R.L2, J);
                           IR : constant Node_Rec := Get_Node (It);
                        begin
                           if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                              for M in 1 .. List_Length (IR.L1) loop
                                 declare
                                    DN : constant Node_Id := List_Item (IR.L1, M);
                                 begin
                                    Init_Single_Comp
                                      ((Def_Node     => DN,
                                        Decl_Node    => It,
                                        Comp_Type    => Resolve_Component_Type (It, DN),
                                        Default_Expr => IR.C2,
                                        Is_Disc      => False,
                                        In_Variant   => True,
                                        Owner_Rec    => Owner_Rec));
                                 end;
                              end loop;
                           elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                              Init_Variant_Part (It, Owner_Rec);
                           end if;
                        end;
                     end loop;
                     Emit_Term (Ctx.E, "jmp " & VP_Done);

                     if Is_Oth then
                        exit;
                     end if;
                     Emit_Label (Ctx.E, Nxt_Var);
                  end;
               end loop;

               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & VP_Done);
               end if;
               Emit_Label (Ctx.E, VP_Done);
            end Init_Variant_Part;

            procedure Init_Variant_Parts_Of_Rec (Rec_N : Node_Id) is
               RR : constant Node_Rec := Get_Node (Rec_N);
               RD : Node_Id           := Nil_Node_Id;
            begin
               if Node_Valid (RR.C2) then
                  declare
                     VD : constant Node_Rec := Get_Node (RR.C2);
                  begin
                     if VD.Def_Kind = A_Type_Definition then
                        if VD.Type_Kind in A_Record_Type_Definition | A_Tagged_Record_Type_Definition then
                           RD := VD.C1;
                        elsif VD.Type_Kind = A_Derived_Record_Extension_Definition then
                           RD := VD.C2;
                        end if;
                     end if;
                  end;
               end if;
               if Node_Valid (RD) and then Get_Node (RD).Def_Kind = A_Record_Definition then
                  declare
                     Items : constant List_Slice := Get_Node (RD).L1;
                  begin
                     for I in 1 .. List_Length (Items) loop
                        declare
                           It : constant Node_Id := List_Item (Items, I);
                        begin
                           if Get_Node (It).Elem_Kind = A_Definition
                             and then Get_Node (It).Def_Kind = A_Variant_Part
                           then
                              Init_Variant_Part (It, Rec_N);
                           end if;
                        end;
                     end loop;
                  end;
               end if;
            end Init_Variant_Parts_Of_Rec;

            -- Save/restore temporary discriminant bindings in Ctx.Vars so discriminant-dependent
            -- component constraints (e.g. Data : Vec (1 .. Len)) and default exprs can reference them!
            type Saved_Disc_Entry is record
               Key      : Node_Id := Nil_Node_Id;
               Had_Prev : Boolean := False;
               Prev_Val : Var_Info;
            end record;
            package Saved_Disc_Vecs is new Ada.Containers.Vectors (Positive, Saved_Disc_Entry);
            Saved_Discs : Saved_Disc_Vecs.Vector;
            Has_Sub_DC  : Boolean := False;
            Sub_DC      : Node_Id := Nil_Node_Id;
         begin
            Collect_Record_Components (Ctx, Dst_Type, Comps);

            -- 5a. Apply subtype or derived-type discriminant constraint (if Dst_Type carries one) or defaults
            if not Skip_Discs then
               declare
                  Probe : Node_Id := Dst_Type;

                  function Resolve_Sub_Mark (M : Node_Id) return Node_Id is
                     N : Node_Id := M;
                  begin
                     if not Node_Valid (N) then
                        return Nil_Node_Id;
                     end if;
                     if Get_Node (N).Elem_Kind = A_Definition and then Get_Node (N).Def_Kind = A_Subtype_Indication then
                        if Node_Valid (Get_Node (N).Sem_Type) then
                           return Get_Node (N).Sem_Type;
                        end if;
                        N := Get_Node (N).C1;
                     end if;
                     if not Node_Valid (N) then
                        return Nil_Node_Id;
                     end if;
                     declare
                        NR : constant Node_Rec := Get_Node (N);
                     begin
                        if NR.Elem_Kind = A_Declaration then
                           return N;
                        elsif Node_Valid (NR.Sem_Type) then
                           return NR.Sem_Type;
                        elsif Node_Valid (NR.Sem_Def) then
                           return Decl_Of_Def_Name (NR.Sem_Def);
                        elsif NR.Elem_Kind = An_Expression and then NR.Expr_Kind = A_Selected_Component
                          and then Node_Valid (NR.C2)
                        then
                           if Node_Valid (Get_Node (NR.C2).Sem_Type) then
                              return Get_Node (NR.C2).Sem_Type;
                           elsif Node_Valid (Get_Node (NR.C2).Sem_Def) then
                              return Decl_Of_Def_Name (Get_Node (NR.C2).Sem_Def);
                           end if;
                        end if;
                     end;
                     return Nil_Node_Id;
                  end Resolve_Sub_Mark;
               begin
                  for Step in 1 .. 16 loop
                     exit when not Node_Valid (Probe);
                     declare
                        PR : constant Node_Rec := Get_Node (Probe);
                     begin
                        if PR.Elem_Kind = A_Declaration and then PR.Decl_Kind = A_Subtype_Declaration
                          and then Node_Valid (PR.C2)
                          and then Get_Node (PR.C2).Def_Kind = A_Subtype_Indication
                        then
                           if Node_Valid (Get_Node (PR.C2).C2)
                             and then Get_Node (Get_Node (PR.C2).C2).Constraint_Kind = A_Discriminant_Constraint
                           then
                              Sub_DC     := Get_Node (PR.C2).C2;
                              Has_Sub_DC := True;
                              exit;
                           end if;
                           declare
                              P_Next : constant Node_Id := Resolve_Sub_Mark (Get_Node (PR.C2).C1);
                           begin
                              exit when not Node_Valid (P_Next) or else P_Next = Probe;
                              Probe := P_Next;
                           end;
                        elsif PR.Elem_Kind = A_Definition and then PR.Def_Kind = A_Subtype_Indication then
                           if Node_Valid (PR.C2)
                             and then Get_Node (PR.C2).Constraint_Kind = A_Discriminant_Constraint
                           then
                              Sub_DC     := PR.C2;
                              Has_Sub_DC := True;
                              exit;
                           end if;
                           declare
                              P_Next : constant Node_Id := Resolve_Sub_Mark (PR.C1);
                           begin
                              exit when not Node_Valid (P_Next) or else P_Next = Probe;
                              Probe := P_Next;
                           end;
                        else
                           declare
                              Full_P : constant Node_Id := Full_Type_Decl (Probe);
                              FPR    : constant Node_Rec :=
                                (if Node_Valid (Full_P) then Get_Node (Full_P) else PR);
                           begin
                              if Node_Valid (FPR.C2)
                                and then Get_Node (FPR.C2).Def_Kind = A_Type_Definition
                                and then Get_Node (FPR.C2).Type_Kind in
                                  A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                                and then Node_Valid (Get_Node (FPR.C2).C1)
                              then
                                 declare
                                    Par_Sub : constant Node_Id := Get_Node (FPR.C2).C1;
                                 begin
                                    if Get_Node (Par_Sub).Def_Kind = A_Subtype_Indication
                                      and then Node_Valid (Get_Node (Par_Sub).C2)
                                      and then Get_Node (Get_Node (Par_Sub).C2).Constraint_Kind = A_Discriminant_Constraint
                                    then
                                       Sub_DC     := Get_Node (Par_Sub).C2;
                                       Has_Sub_DC := True;
                                       exit;
                                    end if;
                                    declare
                                       P_Next : constant Node_Id := Resolve_Sub_Mark (Par_Sub);
                                    begin
                                       exit when not Node_Valid (P_Next) or else P_Next = Probe or else P_Next = Full_P;
                                       Probe := P_Next;
                                    end;
                                 end;
                              else
                                 exit;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
               end;

               if Has_Sub_DC then
                  declare
                     DComps : Comp_Vecs.Vector;
                  begin
                     for C of Comps loop
                        if C.Is_Disc then
                           DComps.Append (C);
                        end if;
                     end loop;
                     Populate_Record_Assocs (Ctx, Dst_Ptr, Dst_Type, Get_Node (Sub_DC).L1, DComps, DComps);
                  end;
               else
                  for C of Comps loop
                     if C.Is_Disc then
                        Init_Single_Comp (C);
                     end if;
                  end loop;
               end if;
            end if;

            -- 5b. Bind initialized discriminants in Ctx.Vars during non-discriminant component init
            for C of Comps loop
               if C.Is_Disc and then Node_Valid (C.Def_Node) then
                  declare
                     Found : Boolean;
                     FE    : Field_Entry;
                  begin
                     Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                     if Found then
                        declare
                           DTI  : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                           DP   : constant String    := Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset);
                           SP   : constant String    := Elem_Storage_Pir_Type (Ctx, DTI);
                           Raw  : constant String    := Next_Reg (Ctx.E, "dv");
                           ValR : Unbounded_String;
                           VI   : Var_Info;
                           SE   : Saved_Disc_Entry;
                        begin
                           Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & DP & ", align " & Img (Safe_Align (Elem_Storage_Align (DTI))));
                           if SP /= To_String (DTI.Pir_Type) then
                              ValR := To_Unbounded_String (Emit_Int_Convert (Ctx, Raw, SP, To_String (DTI.Pir_Type), DTI.Is_Unsigned));
                           else
                              ValR := To_Unbounded_String (Raw);
                           end if;
                           VI.Kind     := VK_Param_Val;
                           VI.Pir_Name := ValR;
                           VI.Pir_Type := DTI.Pir_Type;
                           VI.Ada_Type := C.Comp_Type;
                           VI.Align    := Safe_Align (DTI.Align);
                           SE.Key      := C.Def_Node;
                           if Ctx.Vars.Contains (C.Def_Node) then
                              SE.Had_Prev := True;
                              SE.Prev_Val := Ctx.Vars.Element (C.Def_Node);
                           end if;
                           Saved_Discs.Append (SE);
                           Ctx.Vars.Include (C.Def_Node, VI);
                        end;
                     end if;
                  end;
               end if;
            end loop;

            -- 5c. Initialize non-discriminant, non-variant components
            for C of Comps loop
               if not C.Is_Disc and then not C.In_Variant then
                  Init_Single_Comp (C);
               end if;
            end loop;

            -- 5d. Default-initialize active variant parts along the record inheritance chain
            declare
               Chain : Node_Vecs.Vector;
               Cur   : Node_Id := Unwrap_Record_Decl (Dst_Type);
               Depth : Natural := 0;
            begin
               while Node_Valid (Cur) and then Depth < 64 loop
                  Chain.Append (Cur);
                  Cur   := Get_Parent_Record_Type (Ctx, Cur);
                  Depth := Depth + 1;
               end loop;
               for I in reverse 1 .. Natural (Chain.Length) loop
                  Init_Variant_Parts_Of_Rec (Chain.Element (I));
               end loop;
            end;

            -- 5e. Restore Ctx.Vars discriminant entries
            for SE of Saved_Discs loop
               if SE.Had_Prev then
                  Ctx.Vars.Include (SE.Key, SE.Prev_Val);
               else
                  Ctx.Vars.Exclude (SE.Key);
               end if;
            end loop;
         end;

         -- 5f. Outer controlled Initialize & register (components already initialized & registered above!)
         if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem.all, Dst_Type) then
            Emit_Controlled_Init (Ctx, Dst_Ptr, Dst_Type);
            if not Skip_Fin_Reg then
               Emit_Register_Single_Finalizer (Ctx, Dst_Ptr, Dst_Type);
            end if;
         end if;
         return;
      end if;

      -- 6. Constrained Array -> elementwise default-init loop if needed
      if TI.Kind = TK_Constrained_Array then
         declare
            Elem_T  : constant Node_Id   := Array_Component_Type (Dst_Type);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
         begin
            if Type_Needs_Default_Init (Ctx, Elem_T) then
               declare
                  ND     : constant Positive := (if TI.NDims > 0 then TI.NDims else 1);
                  Dummy  : Expr_Val;
                  Firsts : Str_Array;
                  Lasts  : Str_Array;
                  Tot_E  : Unbounded_String;
                  Tot_B  : Unbounded_String;
                  IV_Slot : constant String := Next_Reg (Ctx.E, "adiv");
                  Hdr_L   : constant String := Next_Label (Ctx.E, "adi_h");
                  Bdy_L   : constant String := Next_Label (Ctx.E, "adi_b");
                  End_L   : constant String := Next_Label (Ctx.E, "adi_e");
                  Cur_I   : constant String := Next_Reg (Ctx.E, "adi");
                  Cond    : constant String := Next_Reg (Ctx.E, "adc");
                  Nxt_I   : constant String := Next_Reg (Ctx.E, "adni");
               begin
                  Dummy.Ada_Type := Dst_Type;
                  Dummy.NDims    := ND;
                  for D in 1 .. ND loop
                     A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                  end loop;
                  A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);

                  Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);

                  Emit_Label (Ctx.E, Hdr_L);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                  Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);

                  Emit_Label (Ctx.E, Bdy_L);
                  declare
                     EP : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, Dst_Ptr, Cur_I);
                  begin
                     Emit_Default_Init (Ctx, EP, Elem_T, Activate_Tasks => Activate_Tasks, Skip_Fin_Reg => Skip_Fin_Reg);
                  end;
                  Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);

                  Emit_Label (Ctx.E, End_L);
               end;
            end if;
         end;
      end if;
   end Emit_Default_Init_Impl;

   procedure Emit_Default_Init
     (Ctx            : in out Context;
      Dst_Ptr        : String;
      Dst_Type       : Node_Id;
      Activate_Tasks : Boolean := False;
      Skip_Fin_Reg   : Boolean := False)
   is
   begin
      Emit_Default_Init_Impl
        (Ctx            => Ctx,
         Dst_Ptr        => Dst_Ptr,
         Dst_Type       => Dst_Type,
         Activate_Tasks => Activate_Tasks,
         Skip_Fin_Reg   => Skip_Fin_Reg,
         Skip_Discs     => False);
   end Emit_Default_Init;

   -- =========================================================================
   -- Emit_Copy_Composite
   -- =========================================================================

   procedure Emit_Copy_Composite
     (Ctx             : in out Context;
      Dst_Ptr         : String;
      Src             : Expr_Val;
      Dst_Type        : Node_Id;
      Is_Assign       : Boolean := False;
      Register_Fin    : Boolean := True;
      Dst_Constrained : Boolean := False)
   is
      Dst_TI : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
      Src_P  : constant String    := To_String (Src.Reg);
   begin
      -- 1. Class-wide T'Class copy (dynamic size via @__ada_tag_size)
      if Dst_TI.Kind = TK_Class_Wide or else Is_Class_Wide (Dst_Type) then
         declare
            Src_Tag : constant String  := Next_Reg (Ctx.E, "cstag");
            Is_Ctrl : constant Boolean := Dst_TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem.all, Dst_Type);
            Dyn_Sz  : Unbounded_String;
         begin
            Emit_Inst (Ctx.E, Src_Tag & " = load.ptr " & Src_P & ", align 8");
            if Is_Assign and then Ctx.Enable_Checks then
               declare
                  Dst_Tag : constant String := Next_Reg (Ctx.E, "cdtag");
                  Neq     : constant String := Next_Reg (Ctx.E, "ctneq");
               begin
                  Emit_Inst (Ctx.E, Dst_Tag & " = load.ptr " & Dst_Ptr & ", align 8");
                  Emit_Inst (Ctx.E, Neq & " = cmp_ne.ptr " & Dst_Tag & ", " & Src_Tag);
                  Emit_Check_Fail_If (Ctx, Neq, "class-wide assignment tag check");
               end;
            end if;

            Emit_Call_Or_Invoke (Ctx, "@__ada_tag_size", Src_Tag, "i64", Dyn_Sz, Nounwind => True);

            if Is_Assign and then Is_Ctrl then
               declare
                  Not_Self : constant String := Next_Reg (Ctx.E, "cnself");
                  Do_L     : constant String := Next_Label (Ctx.E, "cw_cpy");
                  Done_L   : constant String := Next_Label (Ctx.E, "cw_dn");
               begin
                  Emit_Inst (Ctx.E, Not_Self & " = cmp_ne.ptr " & Dst_Ptr & ", " & Src_P);
                  Emit_Term (Ctx.E, "br " & Not_Self & ", " & Do_L & ", " & Done_L);
                  Emit_Label (Ctx.E, Do_L);
                  Emit_Deep_Finalize (Ctx, Dst_Ptr, Dst_Type);
                  Emit_Guarded_Memmove (Ctx, Dst_Ptr, Src_P, To_String (Dyn_Sz), 8);
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  Emit_Term (Ctx.E, "jmp " & Done_L);
                  Emit_Label (Ctx.E, Done_L);
               end;
            else
               Emit_Guarded_Memmove (Ctx, Dst_Ptr, Src_P, To_String (Dyn_Sz), 8);
               if Is_Ctrl then
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  if Register_Fin then
                     Emit_Register_Finalizer (Ctx, Dst_Ptr, Dst_Type);
                  end if;
               end if;
            end if;
            return;
         end;
      end if;

      -- 2. Constrained & Unconstrained Arrays (length check + sliding)
      if Dst_TI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
         declare
            ND      : constant Positive  :=
              (if Dst_TI.NDims > 0 then Dst_TI.NDims
               elsif Src.NDims > 0 then Src.NDims
               else 1);
            Elem_T  : constant Node_Id   := Array_Component_Type (Dst_Type);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
            Elem_Sz : constant Natural   := Elem_Storage_Size (Elem_TI);
            Elem_Al : constant Positive  :=
              (if Dst_TI.Is_Bit_Packed then 1 else Safe_Align (Elem_Storage_Align (Elem_TI)));
            Dst_Val : Expr_Val;
            Firsts  : Str_Array;
            Lasts   : Str_Array;
            Tot_E   : Unbounded_String;
            Tot_B   : Unbounded_String;
         begin
            Dst_Val.Kind     := EK_Addr;
            Dst_Val.Reg      := To_Unbounded_String (Dst_Ptr);
            Dst_Val.Pir_Type := To_Unbounded_String ("ptr");
            Dst_Val.Ada_Type := Dst_Type;
            Dst_Val.Align    := Elem_Al;
            Dst_Val.NDims    := ND;

            if Dst_TI.Kind = TK_Constrained_Array then
               A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Dst_Val, Src, ND);
            end if;

            for D in 1 .. ND loop
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Src, D, Firsts (D), Lasts (D));
            end loop;
            A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);

            if Has_Controlled_Parts (Ctx, Elem_T) then
               -- Elementwise controlled copy
               declare
                  IV_Slot : constant String := Next_Reg (Ctx.E, "aciv");
                  Hdr_L   : constant String := Next_Label (Ctx.E, "ac_h");
                  Bdy_L   : constant String := Next_Label (Ctx.E, "ac_b");
                  End_L   : constant String := Next_Label (Ctx.E, "ac_e");
                  Cur_I   : constant String := Next_Reg (Ctx.E, "aci");
                  Cond    : constant String := Next_Reg (Ctx.E, "acc");
                  Nxt_I   : constant String := Next_Reg (Ctx.E, "acni");
               begin
                  Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);

                  Emit_Label (Ctx.E, Hdr_L);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                  Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);

                  Emit_Label (Ctx.E, Bdy_L);
                  declare
                     DP : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, Dst_Ptr, Cur_I);
                     SP : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, Src_P, Cur_I);
                     SV : Expr_Val;
                  begin
                     SV.Kind     := EK_Addr;
                     SV.Reg      := To_Unbounded_String (SP);
                     SV.Pir_Type := To_Unbounded_String ("ptr");
                     SV.Ada_Type := Elem_T;
                     SV.Align    := Elem_Al;
                     SV.NDims    := Elem_TI.NDims;
                     Emit_Copy_Composite (Ctx, DP, SV, Elem_T, Is_Assign => Is_Assign, Register_Fin => Register_Fin);
                  end;
                  Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);

                  Emit_Label (Ctx.E, End_L);
               end;
            else
               if Dst_TI.Is_Bit_Packed and then Src.Is_Bit_Packed and then Length (Src.Bit_Idx_Reg) > 0 then
                  -- Non-byte-aligned bit-packed source slice: copy bit-by-bit into 0-based Dst_Ptr
                  declare
                     IV_Slot : constant String := Next_Reg (Ctx.E, "bpc_iv");
                     Hdr_L   : constant String := Next_Label (Ctx.E, "bpc_h");
                     Bdy_L   : constant String := Next_Label (Ctx.E, "bpc_b");
                     End_L   : constant String := Next_Label (Ctx.E, "bpc_e");
                     Cur_I   : constant String := Next_Reg (Ctx.E, "bpci");
                     Cond    : constant String := Next_Reg (Ctx.E, "bpcc");
                     S_Idx   : constant String := Next_Reg (Ctx.E, "bpsi");
                     S_Byt   : constant String := Next_Reg (Ctx.E, "bpsb");
                     S_Bit   : constant String := Next_Reg (Ctx.E, "bpso");
                     S_B8    : constant String := Next_Reg (Ctx.E, "bps8");
                     S_Ptr   : constant String := Next_Reg (Ctx.E, "bpsp");
                     S_Val   : constant String := Next_Reg (Ctx.E, "bpsv");
                     S_Sh    : constant String := Next_Reg (Ctx.E, "bpss");
                     Bit     : constant String := Next_Reg (Ctx.E, "bpbt");
                     D_Byt   : constant String := Next_Reg (Ctx.E, "bpdb");
                     D_Bit   : constant String := Next_Reg (Ctx.E, "bpdo");
                     D_B8    : constant String := Next_Reg (Ctx.E, "bpd8");
                     D_Ptr   : constant String := Next_Reg (Ctx.E, "bpdp");
                     D_Old   : constant String := Next_Reg (Ctx.E, "bpdv");
                     D_Msk   : constant String := Next_Reg (Ctx.E, "bpdm");
                     D_Inv   : constant String := Next_Reg (Ctx.E, "bpdi");
                     D_Clr   : constant String := Next_Reg (Ctx.E, "bpdc");
                     D_Sh    : constant String := Next_Reg (Ctx.E, "bpds");
                     D_New   : constant String := Next_Reg (Ctx.E, "bpdn");
                     Nxt_I   : constant String := Next_Reg (Ctx.E, "bpcn");
                  begin
                     Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                     Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_L);

                     Emit_Label (Ctx.E, Hdr_L);
                     Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                     Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                     Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);

                     Emit_Label (Ctx.E, Bdy_L);
                     Emit_Inst (Ctx.E, S_Idx & " = add.i64 " & To_String (Src.Bit_Idx_Reg) & ", " & Cur_I);
                     Emit_Inst (Ctx.E, S_Byt & " = shr.i64 " & S_Idx & ", 3");
                     Emit_Inst (Ctx.E, S_Bit & " = and.i64 " & S_Idx & ", 7");
                     Emit_Inst (Ctx.E, S_B8 & " = trunc.i8 " & S_Bit);
                     Emit_Inst (Ctx.E, S_Ptr & " = ptr_add.i64 " & Src_P & ", " & S_Byt);
                     Emit_Inst (Ctx.E, S_Val & " = load.i8 " & S_Ptr & ", align 1");
                     Emit_Inst (Ctx.E, S_Sh & " = shr.i8 " & S_Val & ", " & S_B8);
                     Emit_Inst (Ctx.E, Bit & " = and.i8 " & S_Sh & ", 1");

                     Emit_Inst (Ctx.E, D_Byt & " = shr.i64 " & Cur_I & ", 3");
                     Emit_Inst (Ctx.E, D_Bit & " = and.i64 " & Cur_I & ", 7");
                     Emit_Inst (Ctx.E, D_B8 & " = trunc.i8 " & D_Bit);
                     Emit_Inst (Ctx.E, D_Ptr & " = ptr_add.i64 " & Dst_Ptr & ", " & D_Byt);
                     Emit_Inst (Ctx.E, D_Old & " = load.i8 " & D_Ptr & ", align 1");
                     Emit_Inst (Ctx.E, D_Msk & " = shl.i8 1, " & D_B8);
                     Emit_Inst (Ctx.E, D_Inv & " = xor.i8 " & D_Msk & ", -1");
                     Emit_Inst (Ctx.E, D_Clr & " = and.i8 " & D_Old & ", " & D_Inv);
                     Emit_Inst (Ctx.E, D_Sh & " = shl.i8 " & Bit & ", " & D_B8);
                     Emit_Inst (Ctx.E, D_New & " = or.i8 " & D_Clr & ", " & D_Sh);
                     Emit_Inst (Ctx.E, "store.i8 " & D_New & ", " & D_Ptr & ", align 1");

                     Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                     Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_L);

                     Emit_Label (Ctx.E, End_L);
                  end;
               else
                  if Dst_TI.Is_Bit_Packed then
                     declare
                        P7 : constant String := Next_Reg (Ctx.E, "bp7");
                        Bs : constant String := Next_Reg (Ctx.E, "bpb");
                     begin
                        Emit_Inst (Ctx.E, P7 & " = add.i64 " & To_String (Tot_E) & ", 7");
                        Emit_Inst (Ctx.E, Bs & " = shr.i64 " & P7 & ", 3");
                        Tot_B := To_Unbounded_String (Bs);
                     end;
                  end if;
                  Emit_Guarded_Memmove (Ctx, Dst_Ptr, Src_P, To_String (Tot_B), Elem_Al);
               end if;
            end if;
            return;
         end;
      end if;

      -- 3. Records & Tagged Records (including Controlled Finalize/Adjust, discriminant check,
      --    and RM 13.6 change-of-representation component-by-component copy)
      if Dst_TI.Kind = TK_Record or else Is_Record (Dst_Type) then
         declare
            Has_Ctrl : constant Boolean  := Has_Controlled_Parts (Ctx, Dst_Type);
            Is_Tag   : constant Boolean  := Dst_TI.Is_Tagged or else Is_Tagged (Dst_Type);
            Sz       : constant Natural  := Dst_TI.Byte_Size;
            Al       : constant Positive := Safe_Align (Dst_TI.Align);
            Src_T    : constant Node_Id  :=
              (if Node_Valid (Src.Ada_Type) then Src.Ada_Type else Dst_Type);
            Comps    : Comp_Vecs.Vector;
            Diff_Rep : Boolean := False;

            procedure Emit_Copy_Single_Comp_Rep (Comp : Comp_Entry) is
               DF, SF  : Boolean;
               DFE, SFE : Field_Entry;
               CTI     : constant Type_Info := Get_Type_Info (Ctx, Comp.Comp_Type);
            begin
               Lookup_Field (Ctx, Dst_Type, Comp.Def_Node, DF, DFE);
               Lookup_Field (Ctx, Src_T, Comp.Def_Node, SF, SFE);
               if not DF or else not SF then
                  return;
               end if;
               declare
                  DP : constant String := Emit_Field_Addr (Ctx, Dst_Ptr, DFE.Byte_Offset);
                  SP : constant String := Emit_Field_Addr (Ctx, Src_P, SFE.Byte_Offset);
               begin
                  if CTI.Kind = TK_Scalar then
                     declare
                        Val_R : constant String := Emit_Load_Scalar_Field (Ctx, SP, SFE, CTI, Comp.Comp_Type);
                     begin
                        Emit_Store_Scalar_Field (Ctx, DP, DFE, Val_R, CTI);
                     end;
                  elsif CTI.Kind = TK_Unconstrained_Array
                    or else (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic)
                  then
                     Emit_Inst (Ctx.E, "memmove " & DP & ", " & SP & ", " & Img (Arr_Desc_Size) & ", align 8");
                  else
                     declare
                        SV : Expr_Val;
                     begin
                        SV.Kind     := EK_Addr;
                        SV.Reg      := To_Unbounded_String (SP);
                        SV.Ada_Type := Comp.Comp_Type;
                        SV.Pir_Type := CTI.Pir_Type;
                        SV.Align    := (if SFE.Has_Explicit_Offset then 1 else Safe_Align (Elem_Storage_Align (CTI)));
                        Emit_Copy_Composite (Ctx, DP, SV, Comp.Comp_Type, Is_Assign => Is_Assign, Register_Fin => False);
                     end;
                  end if;
               end;
            end Emit_Copy_Single_Comp_Rep;

            procedure Emit_Copy_Variant_Part_Rep (VP_Node : Node_Id; Owner_Rec : Node_Id) is
               VPR     : constant Node_Rec := Get_Node (VP_Node);
               D_Name  : constant Node_Id  := VPR.C1;
               D_Def   : Node_Id           := (if Node_Valid (D_Name) then Get_Node (D_Name).Sem_Def else Nil_Node_Id);
               D_Found : Boolean           := False;
               D_FE    : Field_Entry;
               D_Type  : Node_Id           := Nil_Node_Id;
               D_Val64 : Unbounded_String;
               VP_Done : constant String   := Next_Label (Ctx.E, "crvp_dn");
            begin
               if not Node_Valid (D_Def) and then Node_Valid (D_Name) then
                  declare
                     Nm : constant String := To_Lower (Name_Text (Get_Node (D_Name).Name));
                  begin
                     for C of Comps loop
                        if C.Is_Disc and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Nm then
                           D_Def  := C.Def_Node;
                           D_Type := C.Comp_Type;
                           exit;
                        end if;
                     end loop;
                  end;
               elsif Node_Valid (D_Def) then
                  D_Type := Get_Node (D_Def).Sem_Type;
                  if not Node_Valid (D_Type) then
                     for C of Comps loop
                        if C.Is_Disc and then (C.Def_Node = D_Def or else C.Decl_Node = D_Def) then
                           D_Type := C.Comp_Type;
                           exit;
                        end if;
                     end loop;
                  end if;
               end if;

               Lookup_Field (Ctx, Src_T, D_Def, D_Found, D_FE);
               if not D_Found or else not Node_Valid (D_Type) then
                  return;
               end if;

               declare
                  D_TI : constant Type_Info := Get_Type_Info (Ctx, D_Type);
                  DP   : constant String    := Emit_Field_Addr (Ctx, Src_P, D_FE.Byte_Offset);
                  Raw  : constant String    := Emit_Load_Scalar_Field (Ctx, DP, D_FE, D_TI, D_Type);
               begin
                  D_Val64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, To_String (D_TI.Pir_Type), D_TI.Is_Unsigned));
               end;

               for V in 1 .. List_Length (VPR.L1) loop
                  declare
                     Var_N   : constant Node_Id  := List_Item (VPR.L1, V);
                     Var_R   : constant Node_Rec := Get_Node (Var_N);
                     Has_Oth : Boolean           := False;
                     Match_R : constant String   := Eval_Variant_Choices_Match (Ctx, Var_N, To_String (D_Val64), D_Type, Has_Oth);
                     Do_Var  : constant String   := Next_Label (Ctx.E, "crv_do");
                     Nxt_Var : constant String   := Next_Label (Ctx.E, "crv_nx");
                  begin
                     if Has_Oth then
                        Emit_Term (Ctx.E, "jmp " & Do_Var);
                     else
                        Emit_Term (Ctx.E, "br " & Match_R & ", " & Do_Var & ", " & Nxt_Var);
                     end if;

                     Emit_Label (Ctx.E, Do_Var);
                     for J in 1 .. List_Length (Var_R.L2) loop
                        declare
                           It : constant Node_Id  := List_Item (Var_R.L2, J);
                           IR : constant Node_Rec := Get_Node (It);
                        begin
                           if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                              for M in 1 .. List_Length (IR.L1) loop
                                 declare
                                    DN : constant Node_Id := List_Item (IR.L1, M);
                                 begin
                                    Emit_Copy_Single_Comp_Rep
                                      ((Def_Node     => DN,
                                        Decl_Node    => It,
                                        Comp_Type    => Resolve_Component_Type (It, DN),
                                        Default_Expr => IR.C2,
                                        Is_Disc      => False,
                                        In_Variant   => True,
                                        Owner_Rec    => Owner_Rec));
                                 end;
                              end loop;
                           elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                              Emit_Copy_Variant_Part_Rep (It, Owner_Rec);
                           end if;
                        end;
                     end loop;
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & VP_Done);
                     end if;
                     Emit_Label (Ctx.E, Nxt_Var);
                  end;
               end loop;

               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & VP_Done);
               end if;
               Emit_Label (Ctx.E, VP_Done);
            end Emit_Copy_Variant_Part_Rep;

            procedure Emit_Copy_Variant_Parts_Of_Rec (Rec_N : Node_Id) is
               RR : constant Node_Rec := Get_Node (Rec_N);
               RD : Node_Id           := Nil_Node_Id;
            begin
               if Node_Valid (RR.C2) then
                  declare
                     VD : constant Node_Rec := Get_Node (RR.C2);
                  begin
                     if VD.Def_Kind = A_Type_Definition then
                        if VD.Type_Kind in A_Record_Type_Definition | A_Tagged_Record_Type_Definition then
                           RD := VD.C1;
                        elsif VD.Type_Kind = A_Derived_Record_Extension_Definition then
                           RD := VD.C2;
                        end if;
                     end if;
                  end;
               end if;
               if Node_Valid (RD) and then Get_Node (RD).Def_Kind = A_Record_Definition then
                  for I in 1 .. List_Length (Get_Node (RD).L1) loop
                     declare
                        It : constant Node_Id := List_Item (Get_Node (RD).L1, I);
                     begin
                        if Get_Node (It).Elem_Kind = A_Definition
                          and then Get_Node (It).Def_Kind = A_Variant_Part
                        then
                           Emit_Copy_Variant_Part_Rep (It, Rec_N);
                        end if;
                     end;
                  end loop;
               end if;
            end Emit_Copy_Variant_Parts_Of_Rec;
         begin
            Collect_Record_Components (Ctx, Dst_Type, Comps);

            -- Detect RM 13.6 change of representation between derived untagged record types
            if not Is_Tag and then Base_Type_Decl (Dst_Type) /= Base_Type_Decl (Src_T) then
               declare
                  Src_TI : constant Type_Info := Get_Type_Info (Ctx, Src_T);
               begin
                  if Src_TI.Byte_Size /= Dst_TI.Byte_Size then
                     Diff_Rep := True;
                  else
                     for C of Comps loop
                        declare
                           DF, SF   : Boolean;
                           DFE, SFE : Field_Entry;
                        begin
                           Lookup_Field (Ctx, Dst_Type, C.Def_Node, DF, DFE);
                           Lookup_Field (Ctx, Src_T, C.Def_Node, SF, SFE);
                           if DF and then SF
                             and then (DFE.Byte_Offset /= SFE.Byte_Offset
                                       or else DFE.Bit_Offset /= SFE.Bit_Offset
                                       or else DFE.Bit_Size /= SFE.Bit_Size
                                       or else DFE.Has_Explicit_Offset /= SFE.Has_Explicit_Offset)
                           then
                              Diff_Rep := True;
                              exit;
                           end if;
                        end;
                     end loop;
                  end if;
               end;
            end if;

            -- RM 5.2(11): Assignment to a constrained discriminated record must match every discriminant!
            if Is_Assign and then Dst_Constrained and then Ctx.Enable_Checks then
               for C of Comps loop
                  if C.Is_Disc then
                     declare
                        DF, SF   : Boolean;
                        DFE, SFE : Field_Entry;
                     begin
                        Lookup_Field (Ctx, Dst_Type, C.Def_Node, DF, DFE);
                        Lookup_Field (Ctx, (if Diff_Rep then Src_T else Dst_Type), C.Def_Node, SF, SFE);
                        if DF and then SF then
                           declare
                              CTI : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                              DP1 : constant String    := Emit_Field_Addr (Ctx, Dst_Ptr, DFE.Byte_Offset);
                              DP2 : constant String    := Emit_Field_Addr (Ctx, Src_P, SFE.Byte_Offset);
                              V1  : constant String    := Emit_Load_Scalar_Field (Ctx, DP1, DFE, CTI, C.Comp_Type);
                              V2  : constant String    := Emit_Load_Scalar_Field (Ctx, DP2, SFE, CTI, C.Comp_Type);
                              Neq : constant String    := Next_Reg (Ctx.E, "cdne");
                           begin
                              Emit_Inst (Ctx.E, Neq & " = cmp_ne." & To_String (CTI.Pir_Type) & " " & V1 & ", " & V2);
                              Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                           end;
                        end if;
                     end;
                  end if;
               end loop;
            end if;

            if Diff_Rep then
               -- RM 13.6: Component-by-component change-of-representation copy
               for C of Comps loop
                  if not C.In_Variant then
                     Emit_Copy_Single_Comp_Rep (C);
                  end if;
               end loop;
               declare
                  Chain : Node_Vecs.Vector;
                  Cur   : Node_Id := Unwrap_Record_Decl (Dst_Type);
                  Depth : Natural := 0;
               begin
                  while Node_Valid (Cur) and then Depth < 64 loop
                     Chain.Append (Cur);
                     Cur   := Get_Parent_Record_Type (Ctx, Cur);
                     Depth := Depth + 1;
                  end loop;
                  for I in reverse 1 .. Natural (Chain.Length) loop
                     Emit_Copy_Variant_Parts_Of_Rec (Chain.Element (I));
                  end loop;
               end;
            elsif Is_Assign and then Has_Ctrl then
               declare
                  Not_Self : constant String := Next_Reg (Ctx.E, "rnself");
                  Do_L     : constant String := Next_Label (Ctx.E, "rc_cpy");
                  Done_L   : constant String := Next_Label (Ctx.E, "rc_dn");
               begin
                  Emit_Inst (Ctx.E, Not_Self & " = cmp_ne.ptr " & Dst_Ptr & ", " & Src_P);
                  Emit_Term (Ctx.E, "br " & Not_Self & ", " & Do_L & ", " & Done_L);

                  Emit_Label (Ctx.E, Do_L);
                  Emit_Deep_Finalize (Ctx, Dst_Ptr, Dst_Type);

                  if Sz > 0 then
                     if Is_Tag then
                        declare
                           Old_Tag : constant String := Next_Reg (Ctx.E, "otag");
                        begin
                           Emit_Inst (Ctx.E, Old_Tag & " = load.ptr " & Dst_Ptr & ", align 8");
                           Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", " & Img (Sz) & ", align " & Img (Al));
                           Emit_Inst (Ctx.E, "store.ptr " & Old_Tag & ", " & Dst_Ptr & ", align 8");
                        end;
                     else
                        Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", " & Img (Sz) & ", align " & Img (Al));
                     end if;
                  end if;

                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  Emit_Term (Ctx.E, "jmp " & Done_L);
                  Emit_Label (Ctx.E, Done_L);
               end;
            else
               -- Plain copy or initialization copy
               if Sz > 0 then
                  if Is_Tag and then Is_Assign then
                     declare
                        Old_Tag : constant String := Next_Reg (Ctx.E, "otag");
                     begin
                        Emit_Inst (Ctx.E, Old_Tag & " = load.ptr " & Dst_Ptr & ", align 8");
                        Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", " & Img (Sz) & ", align " & Img (Al));
                        Emit_Inst (Ctx.E, "store.ptr " & Old_Tag & ", " & Dst_Ptr & ", align 8");
                     end;
                  else
                     Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", " & Img (Sz) & ", align " & Img (Al));
                  end if;
               end if;

               if Has_Ctrl then
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  if Register_Fin then
                     Emit_Register_Finalizer (Ctx, Dst_Ptr, Dst_Type);
                  end if;
               end if;
            end if;

            -- Deep-copy any discriminant-dependent array component backing buffers so Dst & Src don't alias
            for C of Comps loop
               if not C.Is_Disc and then not C.In_Variant then
                  declare
                     CTI : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                  begin
                     if CTI.Kind = TK_Unconstrained_Array
                       or else (CTI.Kind = TK_Constrained_Array and then CTI.Is_Dynamic)
                     then
                        declare
                           Found : Boolean;
                           FE    : Field_Entry;
                        begin
                           Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                           if Found then
                              declare
                                 FP_D     : constant String    := Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset);
                                 FP_S     : constant String    := Emit_Field_Addr (Ctx, Src_P, FE.Byte_Offset);
                                 Src_Arr  : Expr_Val;
                                 Elem_T   : constant Node_Id   := Array_Component_Type (C.Comp_Type);
                                 Elem_TI  : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                                 Elem_Sz  : constant Natural   := Elem_Storage_Size (Elem_TI);
                                 Elem_Al  : constant Positive  := Safe_Align (Elem_Storage_Align (Elem_TI));
                                 Tot_E    : Unbounded_String;
                                 Tot_B    : Unbounded_String;
                                 Alloc_Sz : constant String    := Next_Reg (Ctx.E, "dcasz");
                                 New_Buf  : Unbounded_String;
                              begin
                                 A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, FP_S, C.Comp_Type, Src_Arr);
                                 A95_CG_Expr.Arrays.Emit_Array_Byte_Size
                                   (Ctx, Src_Arr.First_Regs, Src_Arr.Last_Regs, Src_Arr.NDims, Elem_Sz, Tot_E, Tot_B);
                                 Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                                 Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", " & Img (Elem_Al), "ptr", New_Buf);
                                 Emit_Guarded_Memmove (Ctx, To_String (New_Buf), To_String (Src_Arr.Reg), To_String (Tot_B), Elem_Al);
                                 A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                                   (Ctx, FP_D, To_String (New_Buf), Src_Arr.First_Regs, Src_Arr.Last_Regs, Src_Arr.NDims);
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end loop;

            return;
         end;
      end if;

      -- 4. Fat subprogram pointer
      if Dst_TI.Kind = TK_Fat_Subp then
         Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", 16, align 8");
         return;
      end if;

      -- 5. Fallback fixed-size copy
      if Dst_TI.Byte_Size > 0 then
         Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", " & Img (Dst_TI.Byte_Size) & ", align " & Img (Safe_Align (Dst_TI.Align)));
      end if;
   end Emit_Copy_Composite;

   -- =========================================================================
   -- Controlled Type Lifecycle Hooks (RM 7.6 & 7.6.1 Deep Lifecycle)
   -- =========================================================================

   procedure Emit_Controlled_Init
     (Ctx      : in out Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
   begin
      Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "initialize");
   end Emit_Controlled_Init;

   procedure Emit_Controlled_Adjust
     (Ctx      : in out Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
   begin
      Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "adjust");
   end Emit_Controlled_Adjust;

   procedure Emit_Deep_Adjust
     (Ctx      : in out Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
      TI : Type_Info;
   begin
      if not Node_Valid (Obj_Type) or else not Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;
      TI := Get_Type_Info (Ctx, Obj_Type);

      if TI.Kind = TK_Class_Wide or else Is_Class_Wide (Obj_Type) then
         Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "adjust");
         return;
      end if;

      if TI.Kind = TK_Record or else Is_Record (Obj_Type) then
         -- RM 7.6(15): Adjust inner components BEFORE outer controlled record!
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Obj_Type, Comps);
            for C of Comps loop
               if not C.In_Variant and then Has_Controlled_Parts (Ctx, C.Comp_Type) then
                  declare
                     Found : Boolean;
                     FE    : Field_Entry;
                  begin
                     Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                     if Found then
                        Emit_Deep_Adjust (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type);
                     end if;
                  end;
               end if;
            end loop;
         end;
         if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem.all, Obj_Type) then
            Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "adjust");
         end if;
         return;
      end if;

      if TI.Kind = TK_Constrained_Array then
         declare
            Elem_T  : constant Node_Id   := Array_Component_Type (Obj_Type);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
         begin
            if Has_Controlled_Parts (Ctx, Elem_T) then
               declare
                  ND      : constant Positive := (if TI.NDims > 0 then TI.NDims else 1);
                  Dummy   : Expr_Val;
                  Firsts  : Str_Array;
                  Lasts   : Str_Array;
                  Tot_E   : Unbounded_String;
                  Tot_B   : Unbounded_String;
                  IV_Slot : constant String := Next_Reg (Ctx.E, "adj_i");
                  Hdr_L   : constant String := Next_Label (Ctx.E, "adj_h");
                  Bdy_L   : constant String := Next_Label (Ctx.E, "adj_b");
                  End_L   : constant String := Next_Label (Ctx.E, "adj_e");
                  Cur_I   : constant String := Next_Reg (Ctx.E, "adi");
                  Cond    : constant String := Next_Reg (Ctx.E, "adc");
                  Nxt_I   : constant String := Next_Reg (Ctx.E, "adni");
               begin
                  Dummy.Ada_Type := Obj_Type;
                  Dummy.NDims    := ND;
                  for D in 1 .. ND loop
                     A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                  end loop;
                  A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);
                  Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Emit_Label (Ctx.E, Hdr_L);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                  Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                  Emit_Label (Ctx.E, Bdy_L);
                  Emit_Deep_Adjust (Ctx, Emit_Elem_Ptr (Ctx, Elem_TI, Obj_Ptr, Cur_I), Elem_T);
                  Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Emit_Label (Ctx.E, End_L);
               end;
            end if;
         end;
      end if;
   end Emit_Deep_Adjust;

   procedure Emit_Deep_Finalize
     (Ctx      : in out Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
      TI : Type_Info;
   begin
      if not Node_Valid (Obj_Type) or else not Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;
      TI := Get_Type_Info (Ctx, Obj_Type);

      if TI.Kind = TK_Class_Wide or else Is_Class_Wide (Obj_Type) then
         Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "finalize");
         return;
      end if;

      if TI.Kind = TK_Record or else Is_Record (Obj_Type) then
         -- RM 7.6.1(9): Finalize outer controlled record BEFORE inner controlled components!
         if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem.all, Obj_Type) then
            Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "finalize");
         end if;
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Obj_Type, Comps);
            for K in reverse 1 .. Natural (Comps.Length) loop
               declare
                  C : constant Comp_Entry := Comps.Element (K);
               begin
                  if not C.In_Variant and then Has_Controlled_Parts (Ctx, C.Comp_Type) then
                     declare
                        Found : Boolean;
                        FE    : Field_Entry;
                     begin
                        Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                        if Found then
                           Emit_Deep_Finalize (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type);
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
         return;
      end if;

      if TI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
         declare
            Elem_T  : constant Node_Id   := Array_Component_Type (Obj_Type);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
         begin
            if Has_Controlled_Parts (Ctx, Elem_T) then
               declare
                  ND       : constant Positive := (if TI.NDims > 0 then TI.NDims else 1);
                  Data_Ptr : Unbounded_String  := To_Unbounded_String (Obj_Ptr);
                  Firsts   : Str_Array;
                  Lasts    : Str_Array;
                  Tot_E    : Unbounded_String;
                  Tot_B    : Unbounded_String;
                  IV_Slot  : constant String := Next_Reg (Ctx.E, "dfin_i");
                  Hdr_L    : constant String := Next_Label (Ctx.E, "dfin_h");
                  Bdy_L    : constant String := Next_Label (Ctx.E, "dfin_b");
                  End_L    : constant String := Next_Label (Ctx.E, "dfin_e");
                  Init_I   : constant String := Next_Reg (Ctx.E, "dfi0");
                  Cur_I    : constant String := Next_Reg (Ctx.E, "dfi");
                  Cond     : constant String := Next_Reg (Ctx.E, "dfc");
                  Nxt_I    : constant String := Next_Reg (Ctx.E, "dfni");
               begin
                  if TI.Kind = TK_Unconstrained_Array then
                     declare
                        Unp : Expr_Val;
                     begin
                        A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Obj_Ptr, Obj_Type, Unp);
                        Data_Ptr := Unp.Reg;
                        Firsts   := Unp.First_Regs;
                        Lasts    := Unp.Last_Regs;
                     end;
                  else
                     declare
                        Dummy : Expr_Val;
                     begin
                        Dummy.Ada_Type := Obj_Type;
                        Dummy.NDims    := ND;
                        for D in 1 .. ND loop
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                        end loop;
                     end;
                  end if;
                  A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);

                  -- Finalize elements in reverse order (Tot_E - 1 down to 0)
                  Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Emit_Inst (Ctx.E, Init_I & " = sub.i64 " & To_String (Tot_E) & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Init_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);

                  Emit_Label (Ctx.E, Hdr_L);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Emit_Inst (Ctx.E, Cond & " = cmp_ge_s.i64 " & Cur_I & ", 0");
                  Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);

                  Emit_Label (Ctx.E, Bdy_L);
                  Emit_Deep_Finalize (Ctx, Emit_Elem_Ptr (Ctx, Elem_TI, To_String (Data_Ptr), Cur_I), Elem_T);
                  Emit_Inst (Ctx.E, Nxt_I & " = sub.i64 " & Cur_I & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);

                  Emit_Label (Ctx.E, End_L);
               end;
            end if;
         end;
      end if;
   end Emit_Deep_Finalize;

   procedure Emit_Register_Single_Finalizer
     (Ctx        : in out Context;
      Obj_Ptr    : String;
      Obj_Type   : Node_Id;
      Scope_Mark : String := "")
   is
      Prim_Decl : Node_Id;
      Slot_Idx  : Integer;
      Scope_Arg : constant String :=
        (if Scope_Mark'Length > 0 then Scope_Mark
         elsif Length (Ctx.Cur_Fin_Reg) > 0 then To_String (Ctx.Cur_Fin_Reg)
         else "0");
      Dummy     : Unbounded_String;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      if not Is_Controlled_Type (Ctx.Sem.all, Obj_Type) and then not Get_Type_Info (Ctx, Obj_Type).Is_Controlled then
         return;
      end if;

      Find_Controlled_Prim (Ctx, Obj_Type, "finalize", Prim_Decl, Slot_Idx);

      if Is_Class_Wide (Obj_Type) and then Slot_Idx >= 0 then
         declare
            Tag_R  : constant String := Next_Reg (Ctx.E, "ftag");
            Vt_R   : Unbounded_String;
            Vt_Ok  : constant String := Next_Reg (Ctx.E, "fvtok");
            Slot_P : constant String := Next_Reg (Ctx.E, "fslp");
            Fn_P   : constant String := Next_Reg (Ctx.E, "ffnp");
            L_Reg  : constant String := Next_Label (Ctx.E, "freg_go");
            L_Done : constant String := Next_Label (Ctx.E, "freg_dn");
         begin
            Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & Obj_Ptr & ", align 8");
            Emit_Call_Or_Invoke (Ctx, "@__ada_tag_vtable", Tag_R, "ptr", Vt_R, Nounwind => True);
            Emit_Inst (Ctx.E, Vt_Ok & " = cmp_ne.ptr " & To_String (Vt_R) & ", 0");
            Emit_Term (Ctx.E, "br " & Vt_Ok & ", " & L_Reg & ", " & L_Done);

            Emit_Label (Ctx.E, L_Reg);
            Emit_Inst (Ctx.E, Slot_P & " = elem_ptr ptr, " & To_String (Vt_R) & ", " & Img (Slot_Idx));
            Emit_Inst (Ctx.E, Fn_P & " = load.ptr " & Slot_P & ", align 8");
            Emit_Call_Or_Invoke (Ctx, "@__ada_fin_register", Scope_Arg & ", " & Obj_Ptr & ", " & Fn_P, "void", Dummy, Nounwind => True);
            Emit_Term (Ctx.E, "jmp " & L_Done);

            Emit_Label (Ctx.E, L_Done);
            return;
         end;
      end if;

      if Node_Valid (Prim_Decl) and then not Is_Base_Finalization_Noop (Prim_Decl) then
         declare
            SInfo : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Prim_Decl);
            Fn_R  : constant String    := Next_Reg (Ctx.E, "finfn");
         begin
            Ensure_Extern_Subp (Ctx, SInfo);
            Emit_Inst (Ctx.E, Fn_R & " = addr " & To_String (SInfo.Pir_Name));
            Emit_Call_Or_Invoke (Ctx, "@__ada_fin_register", Scope_Arg & ", " & Obj_Ptr & ", " & Fn_R, "void", Dummy, Nounwind => True);
         end;
      end if;
   end Emit_Register_Single_Finalizer;

   function Ensure_Deep_Finalizer_Thunk (Ctx : in out Context; Obj_Type : Node_Id) return String is
      Mng : constant String := Mangle_Name (Ctx, Obj_Type, "dfin");
      Sym : constant String := (if Mng'Length > 0 and then Mng (Mng'First) = '@' then Mng else "@" & Mng);
   begin
      if Has_Symbol (Ctx.E, Sym) then
         return Sym;
      end if;
      declare
         Saved_F : Func_Buffer;
         Snap    : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
      begin
         Begin_Func (Ctx.E, Saved_F, "func " & Sym & "(%obj: ptr) -> void cc ""c""");
         Reset_Subp_State (Ctx);
         Emit_Deep_Finalize (Ctx, "%obj", Obj_Type);
         if not Is_Terminated (Ctx.E) then
            Emit_Term (Ctx.E, "ret");
         end if;
         End_Func (Ctx.E, Saved_F);
         Restore_Subp_State (Ctx, Snap);
      end;
      return Sym;
   end Ensure_Deep_Finalizer_Thunk;

   procedure Register_Heap_Finalizer
     (Ctx      : in out Context;
      Acc_Type : Node_Id;
      Heap_Ptr : String;
      Obj_Type : Node_Id)
   is
      Coll_Mark : Unbounded_String;
      Acc_Base  : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Acc_Type));
   begin
      if not Node_Valid (Obj_Type) or else not Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;
      if Node_Valid (Acc_Type) and then Ctx.Acc_Collections.Contains (Acc_Type) then
         Coll_Mark := Ctx.Acc_Collections.Element (Acc_Type);
      elsif Node_Valid (Acc_Base) and then Ctx.Acc_Collections.Contains (Acc_Base) then
         Coll_Mark := Ctx.Acc_Collections.Element (Acc_Base);
      else
         return;
      end if;

      declare
         Thunk_Sym : constant String := Ensure_Deep_Finalizer_Thunk (Ctx, Obj_Type);
         Fn_R      : constant String := Next_Reg (Ctx.E, "hfin");
         Dummy     : Unbounded_String;
      begin
         Emit_Inst (Ctx.E, Fn_R & " = addr " & Thunk_Sym);
         Emit_Call_Or_Invoke
           (Ctx, "@__ada_fin_register",
            To_String (Coll_Mark) & ", " & Heap_Ptr & ", " & Fn_R,
            "void", Dummy, Nounwind => True);
      end;
   end Register_Heap_Finalizer;

   procedure Emit_Register_Finalizer
     (Ctx      : in out Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
      TI : Type_Info;
   begin
      if not Node_Valid (Obj_Type) or else not Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;
      TI := Get_Type_Info (Ctx, Obj_Type);

      if TI.Kind = TK_Class_Wide or else Is_Class_Wide (Obj_Type) then
         Emit_Register_Single_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         return;
      end if;

      if TI.Kind = TK_Record or else Is_Record (Obj_Type) then
         -- Register inner controlled components FIRST, outer controlled record LAST
         -- so LIFO @__ada_fin_leave finalizes outer BEFORE inner (RM 7.6.1(9))!
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Obj_Type, Comps);
            for C of Comps loop
               if not C.In_Variant and then Has_Controlled_Parts (Ctx, C.Comp_Type) then
                  declare
                     Found : Boolean;
                     FE    : Field_Entry;
                  begin
                     Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                     if Found then
                        Emit_Register_Finalizer (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type);
                     end if;
                  end;
               end if;
            end loop;
         end;
         if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem.all, Obj_Type) then
            Emit_Register_Single_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         end if;
         return;
      end if;

      if TI.Kind = TK_Constrained_Array then
         declare
            Elem_T  : constant Node_Id   := Array_Component_Type (Obj_Type);
            Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
         begin
            if Has_Controlled_Parts (Ctx, Elem_T) then
               declare
                  ND      : constant Positive := (if TI.NDims > 0 then TI.NDims else 1);
                  Dummy   : Expr_Val;
                  Firsts  : Str_Array;
                  Lasts   : Str_Array;
                  Tot_E   : Unbounded_String;
                  Tot_B   : Unbounded_String;
                  IV_Slot : constant String := Next_Reg (Ctx.E, "rfin_i");
                  Hdr_L   : constant String := Next_Label (Ctx.E, "rfin_h");
                  Bdy_L   : constant String := Next_Label (Ctx.E, "rfin_b");
                  End_L   : constant String := Next_Label (Ctx.E, "rfin_e");
                  Cur_I   : constant String := Next_Reg (Ctx.E, "rfi");
                  Cond    : constant String := Next_Reg (Ctx.E, "rfc");
                  Nxt_I   : constant String := Next_Reg (Ctx.E, "rfni");
               begin
                  Dummy.Ada_Type := Obj_Type;
                  Dummy.NDims    := ND;
                  for D in 1 .. ND loop
                     A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
                  end loop;
                  A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);
                  Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Emit_Label (Ctx.E, Hdr_L);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                  Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                  Emit_Label (Ctx.E, Bdy_L);
                  Emit_Register_Finalizer (Ctx, Emit_Elem_Ptr (Ctx, Elem_TI, Obj_Ptr, Cur_I), Elem_T);
                  Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Emit_Label (Ctx.E, End_L);
               end;
            end if;
         end;
      end if;
   end Emit_Register_Finalizer;

   -- =========================================================================
   -- Emit_Record_Equal (Structural Equality Skipping _tag)
   -- =========================================================================

   function Emit_Record_Equal
     (Ctx      : in out Context;
      P1       : String;
      P2       : String;
      Rec_Type : Node_Id) return String
   is
      TI       : constant Type_Info := Get_Type_Info (Ctx, Rec_Type);
      pragma Unreferenced (TI);
      Comps    : Comp_Vecs.Vector;
      Res_Slot : constant String := Next_Reg (Ctx.E, "req_res");
      Fail_Lbl : constant String := Next_Label (Ctx.E, "req_fail");
      Done_Lbl : constant String := Next_Label (Ctx.E, "req_done");

      -- Compare two array pointers of type Arr_T (constrained arrays inside records)
      function Emit_Nested_Array_Equal (AP1, AP2 : String; Arr_T : Node_Id) return String is
         ATI      : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
         ND       : constant Positive  := (if ATI.NDims > 0 then ATI.NDims else 1);
         Elem_T   : constant Node_Id   := Array_Component_Type (Arr_T);
         Elem_TI  : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
         AR_Slot  : constant String    := Next_Reg (Ctx.E, "naeq_r");
         AIV_Slot : constant String    := Next_Reg (Ctx.E, "naeq_i");
         AHdr     : constant String    := Next_Label (Ctx.E, "naeq_h");
         ABdy     : constant String    := Next_Label (Ctx.E, "naeq_b");
         ANxt     : constant String    := Next_Label (Ctx.E, "naeq_n");
         AFail    : constant String    := Next_Label (Ctx.E, "naeq_f");
         ADone    : constant String    := Next_Label (Ctx.E, "naeq_d");
         Dummy    : Expr_Val;
         Firsts   : Str_Array;
         Lasts    : Str_Array;
         Tot_E    : Unbounded_String;
         Tot_B    : Unbounded_String;
         Cur_I    : constant String    := Next_Reg (Ctx.E, "nai");
         Cond     : constant String    := Next_Reg (Ctx.E, "nac");
         Nxt_I    : constant String    := Next_Reg (Ctx.E, "nani");
         Out_R    : constant String    := Next_Reg (Ctx.E, "naeq");
         A_Data1 : Unbounded_String := To_Unbounded_String (AP1);
         A_Data2 : Unbounded_String := To_Unbounded_String (AP2);
      begin
         if ATI.Kind = TK_Unconstrained_Array
           or else (ATI.Kind = TK_Constrained_Array and then ATI.Is_Dynamic)
         then
            declare
               U1, U2 : Expr_Val;
            begin
               A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, AP1, Arr_T, U1);
               A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, AP2, Arr_T, U2);
               A_Data1 := U1.Reg;
               A_Data2 := U2.Reg;
               Firsts  := U1.First_Regs;
               Lasts   := U1.Last_Regs;
            end;
         else
            Dummy.Ada_Type := Arr_T;
            Dummy.NDims    := ND;
            for D in 1 .. ND loop
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
            end loop;
         end if;
         A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);

         Emit_Entry_Alloca (Ctx.E, AR_Slot & " = alloca.ptr 1, align 1");
         Emit_Entry_Alloca (Ctx.E, AIV_Slot & " = alloca.ptr 8, align 8");
         Emit_Inst (Ctx.E, "store.i8 1, " & AR_Slot & ", align 1");
         Emit_Inst (Ctx.E, "store.i64 0, " & AIV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & AHdr);

         Emit_Label (Ctx.E, AHdr);
         Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & AIV_Slot & ", align 8");
         Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
         Emit_Term (Ctx.E, "br " & Cond & ", " & ABdy & ", " & ADone);

         Emit_Label (Ctx.E, ABdy);
         declare
            EP1 : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (A_Data1), Cur_I);
            EP2 : constant String := Emit_Elem_Ptr (Ctx, Elem_TI, To_String (A_Data2), Cur_I);
            EqR : Unbounded_String;
         begin
            if Elem_TI.Kind = TK_Scalar then
               declare
                  SP : constant String   := Elem_Storage_Pir_Type (Ctx, Elem_TI);
                  Al : constant Positive := Safe_Align (Elem_Storage_Align (Elem_TI));
                  V1 : constant String   := Next_Reg (Ctx.E, "nv1");
                  V2 : constant String   := Next_Reg (Ctx.E, "nv2");
                  C  : constant String   := Next_Reg (Ctx.E, "neq");
               begin
                  Emit_Inst (Ctx.E, V1 & " = load." & SP & " " & EP1 & ", align " & Img (Al));
                  Emit_Inst (Ctx.E, V2 & " = load." & SP & " " & EP2 & ", align " & Img (Al));
                  if Elem_TI.Is_Float then
                     Emit_Inst (Ctx.E, C & " = fcmp_oeq." & SP & " " & V1 & ", " & V2);
                  else
                     Emit_Inst (Ctx.E, C & " = cmp_eq." & SP & " " & V1 & ", " & V2);
                  end if;
                  EqR := To_Unbounded_String (C);
               end;
            elsif Elem_TI.Kind in TK_Record | TK_Class_Wide then
               EqR := To_Unbounded_String (Emit_Record_Equal (Ctx, EP1, EP2, Elem_T));
            elsif Elem_TI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
               EqR := To_Unbounded_String (Emit_Nested_Array_Equal (EP1, EP2, Elem_T));
            else
               EqR := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "neq"));
            end if;
            Emit_Term (Ctx.E, "br " & To_String (EqR) & ", " & ANxt & ", " & AFail);
         end;

         Emit_Label (Ctx.E, ANxt);
         Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
         Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & AIV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & AHdr);

         Emit_Label (Ctx.E, AFail);
         Emit_Inst (Ctx.E, "store.i8 0, " & AR_Slot & ", align 1");
         Emit_Term (Ctx.E, "jmp " & ADone);

         Emit_Label (Ctx.E, ADone);
         Emit_Inst (Ctx.E, Out_R & " = load.i8 " & AR_Slot & ", align 1");
         return Out_R;
      end Emit_Nested_Array_Equal;

      procedure Emit_Compare_Single_Comp (Comp : Comp_Entry) is
         Found   : Boolean;
         FE      : Field_Entry;
         Comp_TI : constant Type_Info := Get_Type_Info (Ctx, Comp.Comp_Type);
         Eq_R    : Unbounded_String;
         Next_L  : constant String := Next_Label (Ctx.E, "req_nxt");
      begin
         Lookup_Field (Ctx, Rec_Type, Comp.Def_Node, Found, FE);
         if not Found then
            return;
         end if;

         declare
            FP1 : constant String := Emit_Field_Addr (Ctx, P1, FE.Byte_Offset);
            FP2 : constant String := Emit_Field_Addr (Ctx, P2, FE.Byte_Offset);
         begin
            if Comp_TI.Kind = TK_Scalar then
               declare
                  V1, V2 : Unbounded_String;
                  C      : constant String := Next_Reg (Ctx.E, "ceq");
               begin
                  if Is_Sub_Byte_Bitfield (FE, Comp_TI) then
                     V1 := To_Unbounded_String (Emit_Load_Bitfield (Ctx, FP1, FE, Comp_TI, Comp.Comp_Type));
                     V2 := To_Unbounded_String (Emit_Load_Bitfield (Ctx, FP2, FE, Comp_TI, Comp.Comp_Type));
                     if Comp_TI.Is_Float then
                        Emit_Inst (Ctx.E, C & " = fcmp_oeq." & To_String (Comp_TI.Pir_Type) & " " & To_String (V1) & ", " & To_String (V2));
                     else
                        Emit_Inst (Ctx.E, C & " = cmp_eq." & To_String (Comp_TI.Pir_Type) & " " & To_String (V1) & ", " & To_String (V2));
                     end if;
                  else
                     declare
                        SP : constant String   := Elem_Storage_Pir_Type (Ctx, Comp_TI);
                        Al : constant Positive :=
                          (if FE.Has_Explicit_Offset then 1 else Safe_Align (Elem_Storage_Align (Comp_TI)));
                        R1 : constant String   := Next_Reg (Ctx.E, "fv1");
                        R2 : constant String   := Next_Reg (Ctx.E, "fv2");
                     begin
                        Emit_Inst (Ctx.E, R1 & " = load." & SP & " " & FP1 & ", align " & Img (Al));
                        Emit_Inst (Ctx.E, R2 & " = load." & SP & " " & FP2 & ", align " & Img (Al));
                        if Comp_TI.Is_Float then
                           Emit_Inst (Ctx.E, C & " = fcmp_oeq." & SP & " " & R1 & ", " & R2);
                        else
                           Emit_Inst (Ctx.E, C & " = cmp_eq." & SP & " " & R1 & ", " & R2);
                        end if;
                     end;
                  end if;
                  Eq_R := To_Unbounded_String (C);
               end;

            elsif Comp_TI.Kind in TK_Record | TK_Class_Wide then
               Eq_R := To_Unbounded_String (Emit_Record_Equal (Ctx, FP1, FP2, Comp.Comp_Type));

            elsif Comp_TI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
               Eq_R := To_Unbounded_String (Emit_Nested_Array_Equal (FP1, FP2, Comp.Comp_Type));

            elsif Comp_TI.Kind = TK_Fat_Subp then
               declare
                  F1  : constant String := Next_Reg (Ctx.E, "fp1");
                  F2  : constant String := Next_Reg (Ctx.E, "fp2");
                  S1P : constant String := Next_Reg (Ctx.E, "sp1");
                  S2P : constant String := Next_Reg (Ctx.E, "sp2");
                  S1  : constant String := Next_Reg (Ctx.E, "sl1");
                  S2  : constant String := Next_Reg (Ctx.E, "sl2");
                  E1  : constant String := Next_Reg (Ctx.E, "fe1");
                  E2  : constant String := Next_Reg (Ctx.E, "fe2");
                  C   : constant String := Next_Reg (Ctx.E, "feq");
               begin
                  Emit_Inst (Ctx.E, F1 & " = load.ptr " & FP1 & ", align 8");
                  Emit_Inst (Ctx.E, F2 & " = load.ptr " & FP2 & ", align 8");
                  Emit_Inst (Ctx.E, S1P & " = ptr_add.i64 " & FP1 & ", 8");
                  Emit_Inst (Ctx.E, S2P & " = ptr_add.i64 " & FP2 & ", 8");
                  Emit_Inst (Ctx.E, S1 & " = load.ptr " & S1P & ", align 8");
                  Emit_Inst (Ctx.E, S2 & " = load.ptr " & S2P & ", align 8");
                  Emit_Inst (Ctx.E, E1 & " = cmp_eq.ptr " & F1 & ", " & F2);
                  Emit_Inst (Ctx.E, E2 & " = cmp_eq.ptr " & S1 & ", " & S2);
                  Emit_Inst (Ctx.E, C & " = and.i8 " & E1 & ", " & E2);
                  Eq_R := To_Unbounded_String (C);
               end;

            else
               return;
            end if;

            Emit_Term (Ctx.E, "br " & To_String (Eq_R) & ", " & Next_L & ", " & Fail_Lbl);
            Emit_Label (Ctx.E, Next_L);
         end;
      end Emit_Compare_Single_Comp;

      -- Compare active variant components for a Variant_Part (discriminant already matched!)
      procedure Emit_Compare_Variant_Part (VP_Node : Node_Id; Owner_Rec : Node_Id) is
         VPR     : constant Node_Rec := Get_Node (VP_Node);
         D_Name  : constant Node_Id  := VPR.C1;
         D_Def   : Node_Id           := (if Node_Valid (D_Name) then Get_Node (D_Name).Sem_Def else Nil_Node_Id);
         D_Found : Boolean           := False;
         D_FE    : Field_Entry;
         D_Type  : Node_Id           := Nil_Node_Id;
         D_Val64 : Unbounded_String;
         VP_Done : constant String   := Next_Label (Ctx.E, "rvp_dn");
      begin
         if not Node_Valid (D_Def) and then Node_Valid (D_Name) then
            declare
               Nm : constant String := To_Lower (Name_Text (Get_Node (D_Name).Name));
            begin
               for C of Comps loop
                  if C.Is_Disc and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Nm then
                     D_Def  := C.Def_Node;
                     D_Type := C.Comp_Type;
                     exit;
                  end if;
               end loop;
            end;
         elsif Node_Valid (D_Def) then
            D_Type := Get_Node (D_Def).Sem_Type;
         end if;

         Lookup_Field (Ctx, Rec_Type, D_Def, D_Found, D_FE);
         if not D_Found or else not Node_Valid (D_Type) then
            return;
         end if;

         declare
            D_TI : constant Type_Info := Get_Type_Info (Ctx, D_Type);
            DP   : constant String    := Emit_Field_Addr (Ctx, P1, D_FE.Byte_Offset);
            Raw  : constant String    := Emit_Load_Scalar_Field (Ctx, DP, D_FE, D_TI, D_Type);
         begin
            D_Val64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, To_String (D_TI.Pir_Type), D_TI.Is_Unsigned));
         end;

         for V in 1 .. List_Length (VPR.L1) loop
            declare
               Var_N   : constant Node_Id  := List_Item (VPR.L1, V);
               Var_R   : constant Node_Rec := Get_Node (Var_N);
               Match_R : Unbounded_String  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "i8", "vm"));
               Is_Oth  : Boolean           := False;
               Do_Var  : constant String   := Next_Label (Ctx.E, "rv_do");
               Nxt_Var : constant String   := Next_Label (Ctx.E, "rv_nx");
            begin
               for K in 1 .. List_Length (Var_R.L1) loop
                  declare
                     Ch  : constant Node_Id  := List_Item (Var_R.L1, K);
                     ChR : constant Node_Rec := Get_Node (Ch);
                  begin
                     if ChR.Def_Kind = An_Others_Choice then
                        Is_Oth := True;
                     elsif ChR.Elem_Kind = A_Definition then
                        declare
                           Pir_T, Lo_R, Hi_R : Unbounded_String;
                           D_Uns : constant Boolean := Get_Type_Info (Ctx, D_Type).Is_Unsigned;
                           Lo64, Hi64 : Unbounded_String;
                           Ge_R  : constant String := Next_Reg (Ctx.E, "vge");
                           Le_R  : constant String := Next_Reg (Ctx.E, "vle");
                           In_R  : constant String := Next_Reg (Ctx.E, "vin");
                           NM    : constant String := Next_Reg (Ctx.E, "vm");
                        begin
                           Emit_Discrete_Range (Ctx, Ch, Pir_T, Lo_R, Hi_R);
                           Lo64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), D_Uns));
                           Hi64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), D_Uns));
                           Emit_Inst (Ctx.E, Ge_R & " = cmp_ge_s.i64 " & To_String (D_Val64) & ", " & To_String (Lo64));
                           Emit_Inst (Ctx.E, Le_R & " = cmp_le_s.i64 " & To_String (D_Val64) & ", " & To_String (Hi64));
                           Emit_Inst (Ctx.E, In_R & " = and.i8 " & Ge_R & ", " & Le_R);
                           Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & In_R);
                           Match_R := To_Unbounded_String (NM);
                        end;
                     else
                        declare
                           CV  : constant Expr_Val := Emit_Expr (Ctx, Ch, D_Type);
                           C64 : constant String   :=
                             Emit_Widen_To_I64 (Ctx, To_String (CV.Reg), To_String (CV.Pir_Type), Get_Type_Info (Ctx, D_Type).Is_Unsigned);
                           Eq  : constant String   := Next_Reg (Ctx.E, "veq");
                           NM  : constant String   := Next_Reg (Ctx.E, "vm");
                        begin
                           Emit_Inst (Ctx.E, Eq & " = cmp_eq.i64 " & To_String (D_Val64) & ", " & C64);
                           Emit_Inst (Ctx.E, NM & " = or.i8 " & To_String (Match_R) & ", " & Eq);
                           Match_R := To_Unbounded_String (NM);
                        end;
                     end if;
                  end;
               end loop;

               if Is_Oth then
                  Emit_Term (Ctx.E, "jmp " & Do_Var);
               else
                  Emit_Term (Ctx.E, "br " & To_String (Match_R) & ", " & Do_Var & ", " & Nxt_Var);
               end if;

               Emit_Label (Ctx.E, Do_Var);
               for J in 1 .. List_Length (Var_R.L2) loop
                  declare
                     It : constant Node_Id  := List_Item (Var_R.L2, J);
                     IR : constant Node_Rec := Get_Node (It);
                  begin
                     if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
                        for M in 1 .. List_Length (IR.L1) loop
                           declare
                              DN : constant Node_Id := List_Item (IR.L1, M);
                           begin
                              Emit_Compare_Single_Comp
                                ((Def_Node     => DN,
                                  Decl_Node    => It,
                                  Comp_Type    => Resolve_Component_Type (It, DN),
                                  Default_Expr => IR.C2,
                                  Is_Disc      => False,
                                  In_Variant   => True,
                                  Owner_Rec    => Owner_Rec));
                           end;
                        end loop;
                     elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
                        Emit_Compare_Variant_Part (It, Owner_Rec);
                     end if;
                  end;
               end loop;
               Emit_Term (Ctx.E, "jmp " & VP_Done);

               if Is_Oth then
                  exit;
               end if;
               Emit_Label (Ctx.E, Nxt_Var);
            end;
         end loop;

         if not Is_Terminated (Ctx.E) then
            Emit_Term (Ctx.E, "jmp " & VP_Done);
         end if;
         Emit_Label (Ctx.E, VP_Done);
      end Emit_Compare_Variant_Part;

      procedure Emit_Variant_Parts_Of_Rec (Rec_N : Node_Id) is
         RR : constant Node_Rec := Get_Node (Rec_N);
         RD : Node_Id           := Nil_Node_Id;
      begin
         if Node_Valid (RR.C2) then
            declare
               VD : constant Node_Rec := Get_Node (RR.C2);
            begin
               if VD.Def_Kind = A_Type_Definition then
                  if VD.Type_Kind in A_Record_Type_Definition | A_Tagged_Record_Type_Definition then
                     RD := VD.C1;
                  elsif VD.Type_Kind = A_Derived_Record_Extension_Definition then
                     RD := VD.C2;
                  end if;
               end if;
            end;
         end if;
         if Node_Valid (RD) and then Get_Node (RD).Def_Kind = A_Record_Definition then
            declare
               Items : constant List_Slice := Get_Node (RD).L1;
            begin
               for I in 1 .. List_Length (Items) loop
                  declare
                     It : constant Node_Id := List_Item (Items, I);
                  begin
                     if Get_Node (It).Elem_Kind = A_Definition
                       and then Get_Node (It).Def_Kind = A_Variant_Part
                     then
                        Emit_Compare_Variant_Part (It, Rec_N);
                     end if;
                  end;
               end loop;
            end;
         end if;
      end Emit_Variant_Parts_Of_Rec;

      Out_R : constant String := Next_Reg (Ctx.E, "req");
   begin
      Collect_Record_Components (Ctx, Rec_Type, Comps);
      if Comps.Is_Empty then
         return Emit_Int_Const (Ctx, 1, "i8", "req");
      end if;

      Emit_Entry_Alloca (Ctx.E, Res_Slot & " = alloca.ptr 1, align 1");
      Emit_Inst (Ctx.E, "store.i8 1, " & Res_Slot & ", align 1");

      -- Compare all discriminants and non-variant components
      for C of Comps loop
         if not C.In_Variant then
            Emit_Compare_Single_Comp (C);
         end if;
      end loop;

      -- Compare active variant parts along the record inheritance chain
      declare
         Chain : Node_Vecs.Vector;
         Cur   : Node_Id := Unwrap_Record_Decl (Rec_Type);
         Depth : Natural := 0;
      begin
         while Node_Valid (Cur) and then Depth < 64 loop
            Chain.Append (Cur);
            Cur   := Get_Parent_Record_Type (Ctx, Cur);
            Depth := Depth + 1;
         end loop;
         for I in reverse 1 .. Natural (Chain.Length) loop
            Emit_Variant_Parts_Of_Rec (Chain.Element (I));
         end loop;
      end;

      Emit_Term (Ctx.E, "jmp " & Done_Lbl);

      Emit_Label (Ctx.E, Fail_Lbl);
      Emit_Inst (Ctx.E, "store.i8 0, " & Res_Slot & ", align 1");
      Emit_Term (Ctx.E, "jmp " & Done_Lbl);

      Emit_Label (Ctx.E, Done_Lbl);
      Emit_Inst (Ctx.E, Out_R & " = load.i8 " & Res_Slot & ", align 1");
      return Out_R;
   end Emit_Record_Equal;

end A95_CG_Expr.Composite;
