-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Records, discriminants, variants, tagged types, extension aggregates,
-- class-wide objects, controlled Initialize/Adjust/Finalize hooks, and allocators.

with A95_Containers.Vectors;
with Asis; use Asis;
with Asis.Store; use Asis.Store;
with A95_Sem; use A95_Sem;
with A95_Sem.Types; use A95_Sem.Types;
with A95_Univ; use A95_Univ;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Call;
with A95_CG_Stmt.Conc;
with Pir_Emit; use Pir_Emit;

package body A95_CG_Expr.Composite is

   subtype Context is A95_CG_State.Context;

   procedure Emit_Guarded_Memmove
     (Ctx     : Context;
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

   package Comp_Vecs is new A95_Containers.Vectors (Positive, Comp_Entry);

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
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Rec_Decl);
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
              and then (TD.Type_Kind = A_Derived_Record_Extension_Definition or else TD.Type_Kind = A_Derived_Type_Definition)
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
                     DN       : constant Node_Id := List_Item (IR.L1, K);
                     DN_Par   : Node_Id := Nil_Node_Id;
                     Eff_Decl : Node_Id := It;
                  begin
                     if Node_Valid (DN) then
                        DN_Par := Get_Node (DN).Parent;
                     end if;
                     if Node_Valid (DN_Par)
                       and then Get_Node (DN_Par).Elem_Kind = A_Declaration
                       and then Get_Node (DN_Par).Decl_Kind = A_Component_Declaration
                     then
                        Eff_Decl := DN_Par;
                     end if;
                     Comp_Vecs.Append (Out_Comps, (Def_Node     => DN,
                         Decl_Node    => Eff_Decl,
                         Comp_Type    => Resolve_Component_Type (Eff_Decl, DN),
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
                        Comp_Vecs.Append (Out_Comps, (Def_Node     => DN,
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
               if (VD.Type_Kind = A_Record_Type_Definition or else VD.Type_Kind = A_Tagged_Record_Type_Definition) then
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
      Comp_Vecs.Clear (Out_Comps);
      while Node_Valid (Cur) and then Cur /= Stop_U and then Depth < 64 loop
         Node_Vecs.Append (Chain, Cur);
         Cur   := Get_Parent_Record_Type (Ctx, Cur);
         Depth := Depth + 1;
      end loop;

      -- Find the most-derived type in Chain that declares A_Known_Discriminant_Part
      declare
         Disc_Idx : Natural := Natural (Node_Vecs.Length (Chain));
      begin
         for I in 1 .. Natural (Node_Vecs.Length (Chain)) loop
            declare
               R_I : constant Node_Rec := Get_Node (Node_Vecs.Element (Chain, I));
            begin
               if Node_Valid (R_I.C1)
                 and then Get_Node (R_I.C1).Def_Kind = A_Known_Discriminant_Part
               then
                  Disc_Idx := I;
                  exit;
               end if;
            end;
         end loop;

         -- RM 4.3.1(14): Discriminants ALWAYS precede non-discriminant components
         -- in positional component order (even when declared on a derived type that
         -- constrains parent discriminants, e.g. `type Child (D2 : T) is new Parent (D1 => D2)`).
         if Disc_Idx >= 1 and then Disc_Idx <= Natural (Node_Vecs.Length (Chain)) then
            declare
               Disc_Rec : constant Node_Id  := Node_Vecs.Element (Chain, Disc_Idx);
               DR       : constant Node_Rec := Get_Node (Disc_Rec);
            begin
               if Node_Valid (DR.C1) and then Get_Node (DR.C1).Def_Kind = A_Known_Discriminant_Part then
                  declare
                     DList : constant List_Slice := Get_Node (DR.C1).L1;
                  begin
                     for I in 1 .. List_Length (DList) loop
                        declare
                           DS  : constant Node_Id  := List_Item (DList, I);
                           DSR : constant Node_Rec := Get_Node (DS);
                        begin
                           for K in 1 .. List_Length (DSR.L1) loop
                              declare
                                 DN : constant Node_Id := List_Item (DSR.L1, K);
                              begin
                                 Comp_Vecs.Append (Out_Comps, (Def_Node     => DN,
                                     Decl_Node    => DS,
                                     Comp_Type    => Resolve_Component_Type (DS, DN),
                                     Default_Expr => DSR.C2,
                                     Is_Disc      => True,
                                     In_Variant   => False,
                                     Owner_Rec    => Disc_Rec));
                              end;
                           end loop;
                        end;
                     end loop;
                  end;
               end if;
            end;
         end if;

         -- Walk root-first so inherited components appear before extension components
         for I in reverse 1 .. Natural (Node_Vecs.Length (Chain)) loop
            declare
               Rec_N : constant Node_Id := Node_Vecs.Element (Chain, I);
            begin
               Collect_Own_Components (Rec_N, Out_Comps, Inc_Disc => False);
            end;
         end loop;
      end;
   end Collect_Record_Components;

   procedure Lookup_Field
     (Ctx      : Context;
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
         Cur := Field_Maps.Find (Ctx.Fields, Key);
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

      Cur_T    : Node_Id := Rec_Type;
      Depth    : Natural := 0;
      Empty_FE : Field_Entry;
   begin
      Found := False;
      FE    := Empty_FE;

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
     (Ctx      : Context;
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
      if (FE.Bit_Size /= 8 and then FE.Bit_Size /= 16 and then FE.Bit_Size /= 32 and then FE.Bit_Size /= 64) then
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
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Comp_Type);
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
     (Ctx       : Context;
      F_Ptr     : String;
      FE        : Field_Entry;
      Comp_TI   : Type_Info;
      Comp_Type : Node_Id := Nil_Node_Id) return String
   is
      Eff_Bits : Natural := FE.Bit_Size;
      Mask     : Unsigned_64;
      Mask_I64 : Integer_64;
   begin
      if FE.Bit_Size >= 64 then
         Eff_Bits := 64;
      elsif FE.Bit_Size = 0 then
         Eff_Bits := 1;
      end if;
      if Eff_Bits >= 64 then
         Mask     := Unsigned_64'Last;
         Mask_I64 := -1;
      else
         Mask     := Shift_Left (Unsigned_64 (1), Eff_Bits) - 1;
         Mask_I64 := Integer_64 (Mask);
      end if;
      declare
         Msk_R    : constant String  := Emit_Int_Const (Ctx, Mask_I64, "i64", "bfm");
         Eff_Span : constant Natural :=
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
               elsif Eff_Span = 2 then
                  declare
                     H : constant String := Next_Reg (Ctx.E, "bfh");
                  begin
                     Emit_Inst (Ctx.E, H & " = load.i16 " & F_Ptr & ", align 1");
                     Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & H);
                  end;
               elsif Eff_Span = 4 then
                  declare
                     W : constant String := Next_Reg (Ctx.E, "bfw");
                  begin
                     Emit_Inst (Ctx.E, W & " = load.i32 " & F_Ptr & ", align 1");
                     Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & W);
                  end;
               elsif (Eff_Span = 3 or else Eff_Span = 5 or else Eff_Span = 6 or else Eff_Span = 7) then
                  -- RM 13.5.1 / 9.10: Exact byte-sized loads so no byte outside 0 .. Eff_Span - 1 is read
                  declare
                     Acc : Unbounded_String;
                  begin
                     for B_Idx in 0 .. Eff_Span - 1 loop
                        declare
                           BP_U : Unbounded_String;
                           BR   : constant String := Next_Reg (Ctx.E, "bfb");
                           B64  : constant String := Next_Reg (Ctx.E, "bfz");
                        begin
                           if B_Idx = 0 then
                              BP_U := To_Unbounded_String (F_Ptr);
                           else
                              BP_U := To_Unbounded_String (Emit_Field_Addr (Ctx, F_Ptr, B_Idx));
                           end if;
                           Emit_Inst (Ctx.E, BR & " = load.i8 " & To_String (BP_U) & ", align 1");
                           Emit_Inst (Ctx.E, B64 & " = zext.i64 " & BR);
                           if B_Idx = 0 then
                              Acc := To_Unbounded_String (B64);
                           else
                              declare
                                 ShB : constant String := Next_Reg (Ctx.E, "bfs");
                                 Nxt : constant String := Next_Reg (Ctx.E, "bfo");
                              begin
                                 Emit_Inst (Ctx.E, ShB & " = shl.i64 " & B64 & ", " & Img (B_Idx * 8));
                                 Emit_Inst (Ctx.E, Nxt & " = or.i64 " & To_String (Acc) & ", " & ShB);
                                 Acc := To_Unbounded_String (Nxt);
                              end;
                           end if;
                        end;
                     end loop;
                     Emit_Inst (Ctx.E, Raw64 & " = add.i64 " & To_String (Acc) & ", 0");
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
      end;
   end Emit_Load_Bitfield;

   procedure Emit_Store_Bitfield
     (Ctx        : Context;
      Base_Ptr   : String;
      Val_Reg    : String;
      Val_Pir    : String;
      Span_Bytes : Natural;
      Bit_Off    : Natural;
      Bit_Size   : Natural)
   is
      V64_U    : Unbounded_String;
      Eff_Bits : Natural := Bit_Size;
      Mask     : Unsigned_64;
      Mask_I64 : Integer_64;
   begin
      if Bit_Size >= 64 then
         Eff_Bits := 64;
      elsif Bit_Size = 0 then
         Eff_Bits := 1;
      end if;
      if Eff_Bits >= 64 then
         Mask     := Unsigned_64'Last;
         Mask_I64 := -1;
      else
         Mask     := Shift_Left (Unsigned_64 (1), Eff_Bits) - 1;
         Mask_I64 := Integer_64 (Mask);
      end if;
      declare
         Msk_R    : constant String  := Emit_Int_Const (Ctx, Mask_I64, "i64", "bfm");
         Eff_Span : constant Natural := Natural'Max (Span_Bytes, (Bit_Off + Eff_Bits + 7) / 8);
         Cl_V     : constant String  := Next_Reg (Ctx.E, "bfcv");
         Sh_V     : constant String  := Next_Reg (Ctx.E, "bfsv");
         Sh_M     : constant String  := Next_Reg (Ctx.E, "bfsm");
         Inv_M    : constant String  := Next_Reg (Ctx.E, "bfim");
         Old64    : constant String  := Next_Reg (Ctx.E, "bfo");
         Clr      : constant String  := Next_Reg (Ctx.E, "bfcl");
         New64    : constant String  := Next_Reg (Ctx.E, "bfn");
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
         elsif Eff_Span = 2 then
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
         elsif Eff_Span = 4 then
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
         elsif (Eff_Span = 3 or else Eff_Span = 5 or else Eff_Span = 6 or else Eff_Span = 7) then
            -- RM 13.5.1 / 9.10: Exact byte-sized load/modify/store across bytes 0 .. Eff_Span - 1
            declare
               Acc : Unbounded_String;
            begin
               for B_Idx in 0 .. Eff_Span - 1 loop
                  declare
                     BP_U : Unbounded_String;
                     BR   : constant String := Next_Reg (Ctx.E, "bfb");
                     B64  : constant String := Next_Reg (Ctx.E, "bfz");
                  begin
                     if B_Idx = 0 then
                        BP_U := To_Unbounded_String (Base_Ptr);
                     else
                        BP_U := To_Unbounded_String (Emit_Field_Addr (Ctx, Base_Ptr, B_Idx));
                     end if;
                     Emit_Inst (Ctx.E, BR & " = load.i8 " & To_String (BP_U) & ", align 1");
                     Emit_Inst (Ctx.E, B64 & " = zext.i64 " & BR);
                     if B_Idx = 0 then
                        Acc := To_Unbounded_String (B64);
                     else
                        declare
                           ShB : constant String := Next_Reg (Ctx.E, "bfs");
                           Nxt : constant String := Next_Reg (Ctx.E, "bfo");
                        begin
                           Emit_Inst (Ctx.E, ShB & " = shl.i64 " & B64 & ", " & Img (B_Idx * 8));
                           Emit_Inst (Ctx.E, Nxt & " = or.i64 " & To_String (Acc) & ", " & ShB);
                           Acc := To_Unbounded_String (Nxt);
                        end;
                     end if;
                  end;
               end loop;
               Emit_Inst (Ctx.E, Clr & " = and.i64 " & To_String (Acc) & ", " & Inv_M);
               Emit_Inst (Ctx.E, New64 & " = or.i64 " & Clr & ", " & Sh_V);
               for B_Idx in 0 .. Eff_Span - 1 loop
                  declare
                     BP_U : Unbounded_String;
                     NB   : constant String := Next_Reg (Ctx.E, "bfnb");
                  begin
                     if B_Idx = 0 then
                        BP_U := To_Unbounded_String (Base_Ptr);
                        Emit_Inst (Ctx.E, NB & " = trunc.i8 " & New64);
                     else
                        BP_U := To_Unbounded_String (Emit_Field_Addr (Ctx, Base_Ptr, B_Idx));
                        declare
                           ShB : constant String := Next_Reg (Ctx.E, "bfsr");
                        begin
                           Emit_Inst (Ctx.E, ShB & " = shr.i64 " & New64 & ", " & Img (B_Idx * 8));
                           Emit_Inst (Ctx.E, NB & " = trunc.i8 " & ShB);
                        end;
                     end if;
                     Emit_Inst (Ctx.E, "store.i8 " & NB & ", " & To_String (BP_U) & ", align 1");
                  end;
               end loop;
            end;
         else
            Emit_Inst (Ctx.E, Old64 & " = load.i64 " & Base_Ptr & ", align 1");
            Emit_Inst (Ctx.E, Clr & " = and.i64 " & Old64 & ", " & Inv_M);
            Emit_Inst (Ctx.E, New64 & " = or.i64 " & Clr & ", " & Sh_V);
            Emit_Inst (Ctx.E, "store.i64 " & New64 & ", " & Base_Ptr & ", align 1");
         end if;
      end;
   end Emit_Store_Bitfield;

   function Emit_Load_Scalar_Field
     (Ctx       : Context;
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
            Store_Pir : constant String := Elem_Storage_Pir_Type (Ctx, Comp_TI);
            Al        : Positive := Safe_Align (Elem_Storage_Align (Comp_TI));
            Raw_R     : constant String := Next_Reg (Ctx.E, "fval");
         begin
            if FE.Has_Explicit_Offset then
               Al := 1;
            end if;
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
     (Ctx     : Context;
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
            Al        : Positive := Safe_Align (Elem_Storage_Align (Comp_TI));
            Final_R   : Unbounded_String  := To_Unbounded_String (Val_Reg);
         begin
            if FE.Has_Explicit_Offset then
               Al := 1;
            end if;
            if Store_Pir /= To_String (Comp_TI.Pir_Type) then
               Final_R := To_Unbounded_String
                 (Emit_Int_Convert (Ctx, Val_Reg, To_String (Comp_TI.Pir_Type), Store_Pir, Comp_TI.Is_Unsigned));
            end if;
            Emit_Inst (Ctx.E, "store." & Store_Pir & " " & To_String (Final_R) & ", " & F_Ptr & ", align " & Img (Al));
         end;
      end if;
   end Emit_Store_Scalar_Field;

   function Is_Variant_Range_Choice (Ch : Node_Id) return Boolean is
      ChR : constant Node_Rec := Get_Node (Ch);
   begin
      if ChR.Elem_Kind = A_Definition then
         return True;
      end if;
      if ChR.Elem_Kind = An_Expression
        and then ChR.Expr_Kind = An_Attribute_Reference
        and then Asis."=" (ChR.Attr_Kind, Asis.A_Range_Attribute)
      then
         return True;
      end if;
      if ChR.Elem_Kind = An_Expression
        and then (ChR.Expr_Kind = An_Identifier or else ChR.Expr_Kind = A_Selected_Component)
      then
         declare
            Def : Node_Id := ChR.Sem_Def;
         begin
            if not Node_Valid (Def) and then ChR.Expr_Kind = A_Selected_Component and then Node_Valid (ChR.C2) then
               Def := Get_Node (ChR.C2).Sem_Def;
            end if;
            if Node_Valid (Def) then
               declare
                  Dcl : constant Node_Id := Decl_Of_Def_Name (Def);
               begin
                  if Node_Valid (Dcl)
                    and then (Get_Node (Dcl).Decl_Kind in Asis.A_Type_Declaration or else Get_Node (Dcl).Decl_Kind = A_Subtype_Declaration or else Get_Node (Dcl).Decl_Kind = A_Formal_Type_Declaration)
                  then
                     return True;
                  end if;
               end;
            end if;
         end;
      end if;
      return False;
   end Is_Variant_Range_Choice;

   procedure Eval_Variant_Choices_Match
     (Ctx       : Context;
      Var_Node  : Node_Id;
      D_Val64   : String;
      D_Type    : Node_Id;
      Has_Oth   : out Boolean;
      Match_Out : out Unbounded_String)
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
            elsif Is_Variant_Range_Choice (Ch) then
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
      Match_Out := Match_R;
   end Eval_Variant_Choices_Match;

   -- Unified dynamic variant-part and record-inheritance-chain walker.
   -- Evaluates discriminant values from Disc_Obj_Ptr (using Disc_Rec_Type layout)
   -- and invokes On_Comp on each active variant component in forward or reverse order.
   generic
      with procedure On_Comp (C : Comp_Entry);
   procedure Walk_Record_Variants
     (Ctx           : Context;
      Rec_Type      : Node_Id;
      Disc_Obj_Ptr  : String;
      Disc_Rec_Type : Node_Id;
      Comps         : Comp_Vecs.Vector;
      Lbl_Prefix    : String;
      Reverse_Order : Boolean := False;
      Stop_Anc      : Node_Id := Nil_Node_Id);

   procedure Walk_Record_Variants
     (Ctx           : Context;
      Rec_Type      : Node_Id;
      Disc_Obj_Ptr  : String;
      Disc_Rec_Type : Node_Id;
      Comps         : Comp_Vecs.Vector;
      Lbl_Prefix    : String;
      Reverse_Order : Boolean := False;
      Stop_Anc      : Node_Id := Nil_Node_Id)
   is
      procedure Walk_Variant_Part (VP_Node : Node_Id; Owner_Rec : Node_Id) is
         VPR     : constant Node_Rec := Get_Node (VP_Node);
         D_Name  : constant Node_Id  := VPR.C1;
         D_Def   : Node_Id           := Nil_Node_Id;
         D_Found : Boolean           := False;
         D_FE    : Field_Entry;
         D_Type  : Node_Id           := Nil_Node_Id;
         D_Val64 : Unbounded_String;
         VP_Done : constant String   := Next_Label (Ctx.E, Lbl_Prefix & "p_dn");

         procedure Handle_Item (It : Node_Id) is
            IR : constant Node_Rec := Get_Node (It);

            procedure Handle_Def (DN : Node_Id) is
            begin
               On_Comp
                 ((Def_Node     => DN,
                   Decl_Node    => It,
                   Comp_Type    => Resolve_Component_Type (It, DN),
                   Default_Expr => IR.C2,
                   Is_Disc      => False,
                   In_Variant   => True,
                   Owner_Rec    => Owner_Rec));
            end Handle_Def;
         begin
            if IR.Elem_Kind = A_Declaration and then IR.Decl_Kind = A_Component_Declaration then
               if Reverse_Order then
                  for M in reverse 1 .. List_Length (IR.L1) loop
                     Handle_Def (List_Item (IR.L1, M));
                  end loop;
               else
                  for M in 1 .. List_Length (IR.L1) loop
                     Handle_Def (List_Item (IR.L1, M));
                  end loop;
               end if;
            elsif IR.Elem_Kind = A_Definition and then IR.Def_Kind = A_Variant_Part then
               Walk_Variant_Part (It, Owner_Rec);
            end if;
         end Handle_Item;
      begin
         if Node_Valid (D_Name) then
            D_Def := Get_Node (D_Name).Sem_Def;
         end if;
         if not Node_Valid (D_Def) and then Node_Valid (D_Name) then
            declare
               Nm : constant String := To_Lower (Name_Text (Get_Node (D_Name).Name));
            begin
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if C.Is_Disc and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Nm then
                        D_Def  := C.Def_Node;
                        D_Type := C.Comp_Type;
                        exit;
                     end if;
                  end;
               end loop;
            end;
         elsif Node_Valid (D_Def) then
            D_Type := Get_Node (D_Def).Sem_Type;
            if not Node_Valid (D_Type) then
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if C.Is_Disc and then (C.Def_Node = D_Def or else C.Decl_Node = D_Def) then
                        D_Type := C.Comp_Type;
                        exit;
                     end if;
                  end;
               end loop;
            end if;
         end if;

         Lookup_Field (Ctx, Disc_Rec_Type, D_Def, D_Found, D_FE);
         if not D_Found or else not Node_Valid (D_Type) then
            return;
         end if;

         declare
            D_TI : constant Type_Info := Get_Type_Info (Ctx, D_Type);
            DP   : constant String    := Emit_Field_Addr (Ctx, Disc_Obj_Ptr, D_FE.Byte_Offset);
            Raw  : constant String    := Emit_Load_Scalar_Field (Ctx, DP, D_FE, D_TI, D_Type);
         begin
            D_Val64 := To_Unbounded_String
              (Emit_Widen_To_I64 (Ctx, Raw, To_String (D_TI.Pir_Type), D_TI.Is_Unsigned));
         end;

         for V in 1 .. List_Length (VPR.L1) loop
            declare
               Var_N   : constant Node_Id  := List_Item (VPR.L1, V);
               Var_R   : constant Node_Rec := Get_Node (Var_N);
               Is_Oth  : Boolean           := False;
               Match_R : Unbounded_String;
               Do_Var  : constant String   := Next_Label (Ctx.E, Lbl_Prefix & "_do");
               Nxt_Var : constant String   := Next_Label (Ctx.E, Lbl_Prefix & "_nx");
            begin
               Eval_Variant_Choices_Match (Ctx, Var_N, To_String (D_Val64), D_Type, Is_Oth, Match_R);
               if Is_Oth then
                  Emit_Term (Ctx.E, "jmp " & Do_Var);
               else
                  Emit_Term (Ctx.E, "br " & To_String (Match_R) & ", " & Do_Var & ", " & Nxt_Var);
               end if;

               Emit_Label (Ctx.E, Do_Var);
               if Reverse_Order then
                  for J in reverse 1 .. List_Length (Var_R.L2) loop
                     Handle_Item (List_Item (Var_R.L2, J));
                  end loop;
               else
                  for J in 1 .. List_Length (Var_R.L2) loop
                     Handle_Item (List_Item (Var_R.L2, J));
                  end loop;
               end if;
               if not Is_Terminated (Ctx.E) then
                  Emit_Term (Ctx.E, "jmp " & VP_Done);
               end if;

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
      end Walk_Variant_Part;

      procedure Walk_Rec_Variants (Rec_N : Node_Id) is
         RR : constant Node_Rec := Get_Node (Rec_N);
         RD : Node_Id           := Nil_Node_Id;
      begin
         if Node_Valid (RR.C2) then
            declare
               VD : constant Node_Rec := Get_Node (RR.C2);
            begin
               if VD.Def_Kind = A_Type_Definition then
                  if (VD.Type_Kind = A_Record_Type_Definition or else VD.Type_Kind = A_Tagged_Record_Type_Definition) then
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

               procedure Check_VP (It : Node_Id) is
               begin
                  if Get_Node (It).Elem_Kind = A_Definition
                    and then Get_Node (It).Def_Kind = A_Variant_Part
                  then
                     Walk_Variant_Part (It, Rec_N);
                  end if;
               end Check_VP;
            begin
               if Reverse_Order then
                  for I in reverse 1 .. List_Length (Items) loop
                     Check_VP (List_Item (Items, I));
                  end loop;
               else
                  for I in 1 .. List_Length (Items) loop
                     Check_VP (List_Item (Items, I));
                  end loop;
               end if;
            end;
         end if;
      end Walk_Rec_Variants;

      Chain  : Node_Vecs.Vector;
      Cur    : Node_Id := Unwrap_Record_Decl (Rec_Type);
      Stop_U : constant Node_Id := Unwrap_Record_Decl (Stop_Anc);
      Depth  : Natural := 0;
   begin
      while Node_Valid (Cur)
        and then (not Node_Valid (Stop_U) or else Cur /= Stop_U)
        and then Depth < 64
      loop
         Node_Vecs.Append (Chain, Cur);
         Cur   := Get_Parent_Record_Type (Ctx, Cur);
         Depth := Depth + 1;
      end loop;
      if Reverse_Order then
         for I in 1 .. Natural (Node_Vecs.Length (Chain)) loop
            Walk_Rec_Variants (Node_Vecs.Element (Chain, I));
         end loop;
      else
         for I in reverse 1 .. Natural (Node_Vecs.Length (Chain)) loop
            Walk_Rec_Variants (Node_Vecs.Element (Chain, I));
         end loop;
      end if;
   end Walk_Record_Variants;

   function Component_Subtype_Indication (Comp : Comp_Entry) return Node_Id is
      DN_Par   : Node_Id := Nil_Node_Id;
      Eff_Decl : Node_Id := Comp.Decl_Node;
   begin
      if Node_Valid (Comp.Def_Node) then
         DN_Par := Get_Node (Comp.Def_Node).Parent;
      end if;
      if Node_Valid (DN_Par)
        and then Get_Node (DN_Par).Elem_Kind = A_Declaration
        and then Get_Node (DN_Par).Decl_Kind = A_Component_Declaration
      then
         Eff_Decl := DN_Par;
      end if;
      if Node_Valid (Eff_Decl) then
         declare
            CR : constant Node_Rec := Get_Node (Eff_Decl);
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
     (Ctx  : Context;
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
                  if not Var_Maps.Contains (Ctx.Vars, Rng_N) then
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
            for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
               if Comp_Vecs.Element (Comps, CI).Is_Disc then
                  Comp_Vecs.Append (DComps, Comp_Vecs.Element (Comps, CI));
               end if;
            end loop;

            for K in 1 .. List_Length (CR.L1) loop
               declare
                  Assoc_N : constant Node_Id := List_Item (CR.L1, K);
               begin
                  if not Var_Maps.Contains (Ctx.Vars, Assoc_N) then
                     declare
                        AR     : constant Node_Rec := Get_Node (Assoc_N);
                        Expr_N : Node_Id := Assoc_N;
                        D_Idx  : Natural := 0;
                     begin
                        if AR.Elem_Kind = An_Association then
                           Expr_N := AR.C2;
                        end if;
                        if AR.Elem_Kind = An_Association
                          and then (List_Length (AR.L1) >= 1 or else Node_Valid (AR.C1))
                        then
                           declare
                              Sel_N : Node_Id := AR.C1;
                           begin
                              if List_Length (AR.L1) >= 1 then
                                 Sel_N := List_Item (AR.L1, 1);
                              end if;
                              declare
                                 Want : constant String := To_Lower (Name_Text (Get_Node (Sel_N).Name));
                              begin
                                 for DI in 1 .. Natural (Comp_Vecs.Length (DComps)) loop
                                    if Node_Valid (Comp_Vecs.Element (DComps, DI).Def_Node)
                                      and then To_Lower (Name_Text (Get_Node (Comp_Vecs.Element (DComps, DI).Def_Node).Name)) = Want
                                    then
                                       D_Idx := DI;
                                       exit;
                                    end if;
                                 end loop;
                              end;
                           end;
                        elsif K <= Natural (Comp_Vecs.Length (DComps)) then
                           D_Idx := K;
                        end if;

                        if D_Idx > 0 then
                           declare
                              D_Type : constant Node_Id   := Comp_Vecs.Element (DComps, D_Idx).Comp_Type;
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

   -- Bind parent discriminant aliases for derived record types that constrain parent
   procedure Emit_Copy_Composite_Impl
     (Ctx             : Context;
      Dst_Ptr         : String;
      Src             : Expr_Val;
      Dst_Type        : Node_Id;
      Is_Assign       : Boolean := False;
      Register_Fin    : Boolean := True;
      Dst_Constrained : Boolean := False;
      Skip_Adjust     : Boolean := False);

   function Is_Pure_Aggregate_Expr
     (Ctx  : Context;
      Expr : Node_Id) return Boolean
   is
      Cur : Node_Id := Expr;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            R : constant Node_Rec := Get_Node (Cur);
         begin
            exit when R.Elem_Kind /= An_Expression;
            case R.Expr_Kind is
               when A_Parenthesized_Expression =>
                  Cur := R.C1;
               when A_Qualified_Expression =>
                  Cur := R.C2;
               when A_Record_Aggregate
                  | An_Extension_Aggregate
                  | A_Positional_Array_Aggregate
                  | A_Named_Array_Aggregate
               =>
                  for I in 1 .. List_Length (R.L1) loop
                     declare
                        Assoc : constant Node_Id  := List_Item (R.L1, I);
                        AR    : constant Node_Rec := Get_Node (Assoc);
                        Val_E : Node_Id := Assoc;
                     begin
                        if AR.Elem_Kind = An_Association then
                           Val_E := AR.C2;
                        end if;
                        if Node_Valid (Val_E) then
                           declare
                              VT : constant Node_Id := Get_Node (Val_E).Sem_Type;
                           begin
                              if Node_Valid (VT)
                                and then Type_Has_Controlled_Parts (Ctx, VT)
                                and then not Is_Pure_Aggregate_Expr (Ctx, Val_E)
                              then
                                 return False;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
                  return True;
               when others =>
                  return False;
            end case;
         end;
      end loop;
      return False;
   end Is_Pure_Aggregate_Expr;

   function Is_Agg_Temp_Reg (R : String) return Boolean is
   begin
      return (R'Length >= 6 and then R (R'First .. R'First + 5) = "%ragg_")
        or else (R'Length >= 6 and then R (R'First .. R'First + 5) = "%eagg_")
        or else (R'Length >= 6 and then R (R'First .. R'First + 5) = "%aagg_");
   end Is_Agg_Temp_Reg;

   -- RM 7.6(12) & 7.6.1(9): True if a record component has a per-object access
   -- discriminant constraint (e.g. `ContentA : Constrained_First (List_Item'Access)`).
   function Comp_Has_Per_Object_Acc_Disc (Comp : Comp_Entry) return Boolean is
      Sub : constant Node_Id := Component_Subtype_Indication (Comp);
   begin
      if not Node_Valid (Sub) then
         return False;
      end if;
      declare
         C2 : constant Node_Id := Get_Node (Sub).C2;
      begin
         if not Node_Valid (C2) or else Get_Node (C2).Constraint_Kind /= A_Discriminant_Constraint then
            return False;
         end if;
         for I in 1 .. List_Length (Get_Node (C2).L1) loop
            declare
               Assoc : constant Node_Id  := List_Item (Get_Node (C2).L1, I);
               AR    : constant Node_Rec := Get_Node (Assoc);
               E     : Node_Id := Assoc;
            begin
               if AR.Elem_Kind = An_Association then
                  E := AR.C2;
               end if;
               while Node_Valid (E) and then Get_Node (E).Elem_Kind = An_Expression
                 and then Get_Node (E).Expr_Kind = A_Parenthesized_Expression
               loop
                  E := Get_Node (E).C1;
               end loop;
               if Node_Valid (E) and then Get_Node (E).Elem_Kind = An_Expression then
                  declare
                     ER : constant Node_Rec := Get_Node (E);
                  begin
                     if ER.Expr_Kind = An_Attribute_Reference
                       and then Asis."=" (ER.Attr_Kind, Asis.An_Access_Attribute)
                     then
                        return True;
                     elsif Node_Valid (ER.Sem_Type) and then Is_Access (ER.Sem_Type) then
                        -- Discriminant reference of access type
                        if Node_Valid (ER.Sem_Def) then
                           declare
                              D : constant Node_Id := Decl_Of_Def_Name (ER.Sem_Def);
                           begin
                              if Node_Valid (D) and then Get_Node (D).Decl_Kind = A_Discriminant_Specification then
                                 return True;
                              end if;
                           end;
                        end if;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end;
      return False;
   end Comp_Has_Per_Object_Acc_Disc;

   -- Helper: For derived record types that constrain parent discriminants
   -- in terms of child discriminants or expressions (e.g.
   -- `type Child (D2 : Index) is new Parent (D1 => D2)`), bind `D1` in Ctx.Vars
   -- and optionally store the computed parent discriminant values into Store_Ptr.
   procedure Bind_Parent_Disc_Aliases
     (Ctx       : Context;
      Rec_Type  : Node_Id;
      Added     : in out Node_Vecs.Vector;
      Store_Ptr : String := "")
   is
      Cur   : Node_Id := Unwrap_Record_Decl (Rec_Type);
      Depth : Natural := 0;
   begin
      while Node_Valid (Cur) and then Depth < 32 loop
         declare
            CR : constant Node_Rec := Get_Node (Cur);
            PT : constant Node_Id  := Get_Parent_Record_Type (Ctx, Cur);
         begin
            if Node_Valid (PT) and then Node_Valid (CR.C2) then
               declare
                  TD : constant Node_Rec := Get_Node (CR.C2);
               begin
                  -- RM 3.4(6), RM 3.7(18): Only bind/store parent discriminant constraints when
                  -- Cur is a tagged record extension (which hides constrained parent discriminants)
                  -- OR declares its own A_Known_Discriminant_Part (replacing parent discriminants).
                  -- Constrained untagged derived first subtypes (`type T is new Parent (TRUE, 3)`)
                  -- inherit Parent's discriminants on T'Base, so aggregates of T'Base supply their
                  -- own discriminant values and must NOT be overwritten by T's subtype constraint!
                  if TD.Def_Kind = A_Type_Definition
                    and then (TD.Type_Kind = A_Derived_Record_Extension_Definition
                              or else (TD.Type_Kind = A_Derived_Type_Definition
                                       and then Node_Valid (CR.C1)
                                       and then Get_Node (CR.C1).Def_Kind = A_Known_Discriminant_Part))
                    and then Node_Valid (TD.C1)
                    and then Get_Node (TD.C1).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (TD.C1).C2)
                    and then Get_Node (Get_Node (TD.C1).C2).Constraint_Kind = A_Discriminant_Constraint
                  then
                     declare
                        DC_Assocs : constant List_Slice := Get_Node (Get_Node (TD.C1).C2).L1;
                        P_Comps   : Comp_Vecs.Vector;
                        P_Discs   : Comp_Vecs.Vector;
                        Pos_K     : Natural := 0;
                     begin
                        Collect_Record_Components (Ctx, PT, P_Comps);
                        for PCI in 1 .. Natural (Comp_Vecs.Length (P_Comps)) loop
                           if Comp_Vecs.Element (P_Comps, PCI).Is_Disc then
                              Comp_Vecs.Append (P_Discs, Comp_Vecs.Element (P_Comps, PCI));
                           end if;
                        end loop;
                        for I in 1 .. List_Length (DC_Assocs) loop
                           declare
                              A_N    : constant Node_Id  := List_Item (DC_Assocs, I);
                              A_R    : constant Node_Rec := Get_Node (A_N);
                              Expr_N : Node_Id := A_N;
                              procedure Bind_One (PD : Comp_Entry) is
                              begin
                                 if Node_Valid (PD.Def_Node)
                                   and then (Store_Ptr'Length > 0 or else not Var_Maps.Contains (Ctx.Vars, PD.Def_Node))
                                 then
                                    declare
                                       DTI : constant Type_Info := Get_Type_Info (Ctx, PD.Comp_Type);
                                       EV  : constant Expr_Val  := Emit_Expr (Ctx, Expr_N, PD.Comp_Type);
                                       VI  : Var_Info;
                                    begin
                                       if Length (EV.Reg) > 0 then
                                          declare
                                             Conv_R : constant String :=
                                               Emit_Typed_Scalar_Convert
                                                 (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                                                  PD.Comp_Type, To_String (DTI.Pir_Type),
                                                  Check_Range => (Store_Ptr'Length > 0 and then Ctx.Enable_Checks));
                                          begin
                                             if Store_Ptr'Length > 0 then
                                                declare
                                                   PF  : Boolean;
                                                   PFE : Field_Entry;
                                                begin
                                                   Lookup_Field (Ctx, Rec_Type, PD.Def_Node, PF, PFE);
                                                   if not PF then
                                                      Lookup_Field (Ctx, PT, PD.Def_Node, PF, PFE);
                                                   end if;
                                                   if PF then
                                                      Emit_Store_Scalar_Field
                                                        (Ctx, Emit_Field_Addr (Ctx, Store_Ptr, PFE.Byte_Offset),
                                                         PFE, Conv_R, DTI);
                                                   end if;
                                                end;
                                             end if;
                                             if not Var_Maps.Contains (Ctx.Vars, PD.Def_Node) then
                                                Node_Vecs.Append (Added, PD.Def_Node);
                                             end if;
                                             VI.Kind     := VK_Param_Val;
                                             VI.Pir_Name := To_Unbounded_String (Conv_R);
                                             VI.Pir_Type := DTI.Pir_Type;
                                             VI.Ada_Type := PD.Comp_Type;
                                             VI.Align    := Safe_Align (DTI.Align);
                                             Var_Maps.Include (Ctx.Vars, PD.Def_Node, VI);
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end Bind_One;
                           begin
                              if A_R.Elem_Kind = An_Association then
                                 Expr_N := A_R.C2;
                              end if;
                              if A_R.Elem_Kind = An_Association and then List_Length (A_R.L1) > 0 then
                                 for S in 1 .. List_Length (A_R.L1) loop
                                    declare
                                       Want : constant String := To_Lower (Name_Text (Get_Node (List_Item (A_R.L1, S)).Name));
                                    begin
                                       for PDI in 1 .. Natural (Comp_Vecs.Length (P_Discs)) loop
                                          declare
                                             PD : constant Comp_Entry := Comp_Vecs.Element (P_Discs, PDI);
                                          begin
                                             if Node_Valid (PD.Def_Node)
                                               and then To_Lower (Name_Text (Get_Node (PD.Def_Node).Name)) = Want
                                             then
                                                Bind_One (PD);
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                    end;
                                 end loop;
                              else
                                 Pos_K := Pos_K + 1;
                                 if Pos_K <= Natural (Comp_Vecs.Length (P_Discs)) then
                                    Bind_One (Comp_Vecs.Element (P_Discs, Pos_K));
                                 end if;
                              end if;
                           end;
                        end loop;
                     end;
                  end if;
               end;
            end if;
            Cur   := PT;
            Depth := Depth + 1;
         end;
      end loop;
   end Bind_Parent_Disc_Aliases;

   procedure Store_Expr_Into_Component
     (Ctx       : Context;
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
      Expr_Tgt      : Node_Id            := Comp.Comp_Type;
      Comp_TI       : constant Type_Info := Get_Type_Info (Ctx, Comp.Comp_Type);
      Val           : Expr_Val;
      Has_IC_Bounds : Boolean := False;
      IC_NDims      : Natural := 0;
      IC_Firsts     : Str_Array;
      IC_Lasts      : Str_Array;
   begin
      if Has_Inline_IC then
         Expr_Tgt := Comp_Sub;
      end if;
      if Has_Inline_IC and then not Comp.Is_Disc then
         declare
            All_C  : Comp_Vecs.Vector;
            Added  : Node_Vecs.Vector;
            IC_N   : constant Node_Id := Get_Node (Comp_Sub).C2;
         begin
            Collect_Record_Components (Ctx, Rec_Type, All_C);
            for CI in 1 .. Natural (Comp_Vecs.Length (All_C)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (All_C, CI);
               begin
                  if C.Is_Disc and then Node_Valid (C.Def_Node) and then not Var_Maps.Contains (Ctx.Vars, C.Def_Node) then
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
                              Var_Maps.Include (Ctx.Vars, C.Def_Node, VI);
                              Node_Vecs.Append (Added, C.Def_Node);
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;
            Bind_Parent_Disc_Aliases (Ctx, Rec_Type, Added);
            Val := Emit_Expr (Ctx, Val_Expr, Expr_Tgt);
            -- Evaluate inline index constraint bounds while discriminants are in scope (RM 4.3.1(18))
            if Comp_TI.Kind = TK_Unconstrained_Array
              or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
            then
               IC_NDims := List_Length (Get_Node (IC_N).L1);
               if IC_NDims >= 1 and then IC_NDims <= Max_Array_Dims then
                  Has_IC_Bounds := True;
                  for D in 1 .. IC_NDims loop
                     declare
                        Rng     : constant Node_Id := List_Item (Get_Node (IC_N).L1, D);
                        Idx_T   : constant Node_Id := Array_Index_Type (Comp.Comp_Type, D);
                        Has_Rep : constant Boolean :=
                          Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep;
                        Is_U    : Boolean := False;
                        Pir_T, Lo_R, Hi_R : Unbounded_String;
                     begin
                        if not Has_Rep and then Node_Valid (Idx_T) then
                           Is_U := Get_Type_Info (Ctx, Idx_T).Is_Unsigned;
                        end if;
                        if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Rng) and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Hi, Rng) then
                           IC_Firsts (D) := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, Rng);
                           IC_Lasts (D)  := Node_Str_Maps.Element (Ctx.Dyn_Sub_Hi, Rng);
                        else
                           Emit_Discrete_Range (Ctx, Rng, Pir_T, Lo_R, Hi_R);
                           if Has_Rep then
                              Lo_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Lo_R), To_String (Pir_T), Idx_T));
                              Hi_R := To_Unbounded_String (Emit_Enum_Rep_To_Pos (Ctx, To_String (Hi_R), To_String (Pir_T), Idx_T));
                           end if;
                           IC_Firsts (D) := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Is_U));
                           IC_Lasts (D)  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Is_U));
                        end if;
                     end;
                  end loop;
               end if;
            end if;
            for AI in 1 .. Natural (Node_Vecs.Length (Added)) loop
               Var_Maps.Exclude (Ctx.Vars, Node_Vecs.Element (Added, AI));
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
               Scalar_Tgt : Node_Id := Comp.Comp_Type;
               Empty_FE   : Field_Entry;
            begin
               if Node_Valid (Comp_Sub)
                 and then not Is_Access (Comp.Comp_Type)
                 and then Node_Valid (Get_Node (Comp_Sub).C2)
                 and then (Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Simple_Expression_Range or else Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Range_Attribute_Reference or else Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Digits_Constraint or else Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Delta_Constraint)
               then
                  Scalar_Tgt := Comp_Sub;
               end if;
               declare
                  Conv_R : constant String :=
                    Emit_Typed_Scalar_Convert
                      (Ctx         => Ctx,
                       Val_Reg     => To_String (Val.Reg),
                       Src_Type    => Val.Ada_Type,
                       Src_Pir     => To_String (Val.Pir_Type),
                       Dst_Type    => Scalar_Tgt,
                       Dst_Pir     => To_String (Comp_TI.Pir_Type),
                       Check_Range => Ctx.Enable_Checks);
               begin
                  if Found then
                     Emit_Store_Scalar_Field (Ctx, F_Ptr, FE, Conv_R, Comp_TI);
                  else
                     Emit_Store_Scalar_Field (Ctx, F_Ptr, Empty_FE, Conv_R, Comp_TI);
                  end if;
               end;
            end;
         elsif Comp_TI.Kind = TK_Unconstrained_Array
           or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
         then
            -- Discriminant-dependent / dynamic array component stored as inline @AdaArrDesc
            declare
               ND       : Positive := 1;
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
               if Has_IC_Bounds then
                  ND := Positive (IC_NDims);
               elsif Comp_TI.NDims > 0 then
                  ND := Comp_TI.NDims;
               elsif Val.NDims > 0 then
                  ND := Val.NDims;
               end if;
               if Has_IC_Bounds then
                  Firsts := IC_Firsts;
                  Lasts  := IC_Lasts;
                  if Ctx.Enable_Checks then
                     declare
                        Tgt_Arr : Expr_Val;
                     begin
                        Tgt_Arr.Kind       := EK_Slice;
                        Tgt_Arr.Ada_Type   := Comp.Comp_Type;
                        Tgt_Arr.NDims      := ND;
                        Tgt_Arr.First_Regs := Firsts;
                        Tgt_Arr.Last_Regs  := Lasts;
                        A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Tgt_Arr, Val, ND);
                     end;
                  end if;
               elsif Comp_TI.Kind = TK_Constrained_Array then
                  declare
                     Tgt_Arr : Expr_Val;
                  begin
                     Tgt_Arr.Kind     := EK_Addr;
                     Tgt_Arr.Ada_Type := Comp.Comp_Type;
                     Tgt_Arr.NDims    := ND;
                     for D in 1 .. ND loop
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Tgt_Arr, D, Firsts (D), Lasts (D));
                     end loop;
                     if Ctx.Enable_Checks then
                        Tgt_Arr.Kind       := EK_Slice;
                        Tgt_Arr.First_Regs := Firsts;
                        Tgt_Arr.Last_Regs  := Lasts;
                        A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Tgt_Arr, Val, ND);
                     end if;
                  end;
               else
                  for D in 1 .. ND loop
                     A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Val, D, Firsts (D), Lasts (D));
                  end loop;
               end if;
               A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Sz, Tot_E, Tot_B);
               if Found and then Field_Is_Inline_Array (FE, Comp_TI) then
                  -- Component laid out inline by a record representation clause (RM 13.5.1):
                  -- copy flat element bytes directly into the record without a heap descriptor.
                  Emit_Guarded_Memmove (Ctx, F_Ptr, To_String (Val.Reg), To_String (Tot_B), 1);
               else
                  Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", " & Img (Elem_Al), "ptr", Data_Ptr);
                  Emit_Guarded_Memmove (Ctx, To_String (Data_Ptr), To_String (Val.Reg), To_String (Tot_B), Elem_Al);
                  A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, F_Ptr, To_String (Data_Ptr), Firsts, Lasts, ND);
               end if;
            end;
         else
            Emit_Copy_Composite_Impl
              (Ctx, F_Ptr, Val, Comp.Comp_Type,
               Is_Assign    => False,
               Register_Fin => False,
               Skip_Adjust  => Is_Pure_Aggregate_Expr (Ctx, Val_Expr));
            -- RM 4.3.1(18): If the record component has a discriminant constraint (e.g. `E : PRIV1 (0)`
            -- or `G : PRIV1 (D6)`), verify the copied component's discriminants match!
            if Ctx.Enable_Checks and then Comp_TI.Kind = TK_Record then
               declare
                  DC_Node : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (Comp_Sub)
                    and then Node_Valid (Get_Node (Comp_Sub).C2)
                    and then Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Discriminant_Constraint
                  then
                     DC_Node := Get_Node (Comp_Sub).C2;
                  elsif Node_Valid (Comp.Comp_Type)
                    and then Get_Node (Comp.Comp_Type).Elem_Kind = A_Declaration
                    and then Get_Node (Comp.Comp_Type).Decl_Kind = A_Subtype_Declaration
                    and then Node_Valid (Get_Node (Comp.Comp_Type).C2)
                    and then Get_Node (Get_Node (Comp.Comp_Type).C2).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Get_Node (Comp.Comp_Type).C2).C2)
                    and then Get_Node (Get_Node (Get_Node (Comp.Comp_Type).C2).C2).Constraint_Kind = A_Discriminant_Constraint
                  then
                     DC_Node := Get_Node (Get_Node (Comp.Comp_Type).C2).C2;
                  end if;

                  if Node_Valid (DC_Node) then
                     declare
                        Enc_Comps : Comp_Vecs.Vector;
                        Added     : Node_Vecs.Vector;
                        Sub_Comps : Comp_Vecs.Vector;
                        Sub_Discs : Comp_Vecs.Vector;
                        Assocs    : constant List_Slice := Get_Node (DC_Node).L1;
                     begin
                        -- Bind enclosing record's discriminants in Ctx.Vars so `G : PRIV1 (D6)` resolves D6
                        Collect_Record_Components (Ctx, Rec_Type, Enc_Comps);
                        for ECI in 1 .. Natural (Comp_Vecs.Length (Enc_Comps)) loop
                           declare
                              C : constant Comp_Entry := Comp_Vecs.Element (Enc_Comps, ECI);
                           begin
                              if C.Is_Disc and then Node_Valid (C.Def_Node) and then not Var_Maps.Contains (Ctx.Vars, C.Def_Node) then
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
                                          Var_Maps.Include (Ctx.Vars, C.Def_Node, VI);
                                          Node_Vecs.Append (Added, C.Def_Node);
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;
                        Bind_Parent_Disc_Aliases (Ctx, Rec_Type, Added);

                        Collect_Record_Components (Ctx, Comp.Comp_Type, Sub_Comps);
                        for SCI in 1 .. Natural (Comp_Vecs.Length (Sub_Comps)) loop
                           if Comp_Vecs.Element (Sub_Comps, SCI).Is_Disc then
                              Comp_Vecs.Append (Sub_Discs, Comp_Vecs.Element (Sub_Comps, SCI));
                           end if;
                        end loop;

                        for AI in 1 .. List_Length (Assocs) loop
                           declare
                              Assoc : constant Node_Id  := List_Item (Assocs, AI);
                              AR    : constant Node_Rec := Get_Node (Assoc);
                              Expr  : Node_Id := Assoc;
                              D_Idx : Natural := 0;
                           begin
                              if AR.Elem_Kind = An_Association then
                                 Expr := AR.C2;
                              end if;
                              if AR.Elem_Kind = An_Association
                                and then (List_Length (AR.L1) >= 1 or else Node_Valid (AR.C1))
                              then
                                 declare
                                    Sel : Node_Id := AR.C1;
                                 begin
                                    if List_Length (AR.L1) >= 1 then
                                       Sel := List_Item (AR.L1, 1);
                                    end if;
                                    declare
                                       Nm : constant String := To_Lower (Name_Text (Get_Node (Sel).Name));
                                    begin
                                       for DI in 1 .. Natural (Comp_Vecs.Length (Sub_Discs)) loop
                                          if To_Lower (Name_Text (Get_Node (Comp_Vecs.Element (Sub_Discs, DI).Def_Node).Name)) = Nm then
                                             D_Idx := DI;
                                             exit;
                                          end if;
                                       end loop;
                                    end;
                                 end;
                              elsif AI <= Natural (Comp_Vecs.Length (Sub_Discs)) then
                                 D_Idx := AI;
                              end if;

                              if D_Idx > 0 and then Node_Valid (Expr) then
                                 declare
                                    DC   : constant Comp_Entry := Comp_Vecs.Element (Sub_Discs, D_Idx);
                                    DF   : Boolean;
                                    DFE  : Field_Entry;
                                 begin
                                    Lookup_Field (Ctx, Comp.Comp_Type, DC.Def_Node, DF, DFE);
                                    if DF then
                                       declare
                                          DTI  : constant Type_Info := Get_Type_Info (Ctx, DC.Comp_Type);
                                          DP   : constant String    := Emit_Field_Addr (Ctx, F_Ptr, DFE.Byte_Offset);
                                          ActR : constant String    := Emit_Load_Scalar_Field (Ctx, DP, DFE, DTI, DC.Comp_Type);
                                          E64  : Unbounded_String;
                                          A64  : constant String    :=
                                            Emit_Widen_To_I64 (Ctx, ActR, To_String (DTI.Pir_Type), DTI.Is_Unsigned);
                                          Neq  : constant String    := Next_Reg (Ctx.E, "cdne");
                                       begin
                                          if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Assoc) then
                                             E64 := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, Assoc);
                                          else
                                             declare
                                                ExpV : constant Expr_Val := Emit_Expr (Ctx, Expr, DC.Comp_Type);
                                             begin
                                                E64 := To_Unbounded_String
                                                  (Emit_Widen_To_I64 (Ctx, To_String (ExpV.Reg), To_String (ExpV.Pir_Type), DTI.Is_Unsigned));
                                             end;
                                          end if;
                                          Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & A64 & ", " & To_String (E64));
                                          Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                       end;
                                    end if;
                                 end;
                              end if;
                           end;
                        end loop;

                        for AI in 1 .. Natural (Node_Vecs.Length (Added)) loop
                           Var_Maps.Exclude (Ctx.Vars, Node_Vecs.Element (Added, AI));
                        end loop;
                     end;
                  end if;
               end;
            end if;
         end if;
      end;
   end Store_Expr_Into_Component;

   procedure Emit_Store_Tag
     (Ctx       : Context;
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
     (Ctx     : Context;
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
         SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Spec_T);
      begin
         for I in 1 .. Natural (Node_Vecs.Length (SI.Primitives)) loop
            declare
               P_Node : constant Node_Id := Node_Vecs.Element (SI.Primitives, I);
               DN     : Node_Id;
               PD     : Node_Id;
            begin
               if Get_Node (P_Node).Elem_Kind = A_Defining_Name then
                  DN := P_Node;
               else
                  DN := First_Def_Name (P_Node);
               end if;
               if Get_Node (P_Node).Elem_Kind = A_Declaration then
                  PD := P_Node;
               else
                  PD := Decl_Of_Def_Name (P_Node);
               end if;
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
     (Ctx       : Context;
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
      if not Is_Controlled_Type (Ctx.Sem, Obj_Type) and then not Get_Type_Info (Ctx, Obj_Type).Is_Controlled then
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
            Emit_Call_Or_Invoke (Ctx, To_String (SInfo.Pir_Name), Obj_Ptr);
         end;
      end if;
   end Emit_Controlled_Call;

   function Is_Exception_Id_Type (T : Node_Id) return Boolean is
      FT : Node_Id := Nil_Node_Id;
      DN : Node_Id := Nil_Node_Id;
      U  : Unit_Id := Nil_Unit_Id;
   begin
      if Node_Valid (T) then
         FT := Full_Type_Decl (Base_Type_Decl (T));
      end if;
      if Node_Valid (FT) then
         DN := First_Def_Name (FT);
         U  := Get_Node (FT).Unit;
      end if;
      return Node_Valid (DN) and then Unit_Valid (U)
        and then To_Lower (To_String (Get_Unit (U).Full_Name) & "." & Name_Text (Get_Node (DN).Name))
          = "ada.exceptions.exception_id";
   end Is_Exception_Id_Type;

   function Type_Needs_Default_Init (Ctx : Context; T : Node_Id) return Boolean is
      TI : constant Type_Info := Get_Type_Info (Ctx, T);
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      if TI.Kind = TK_Scalar then
         return Is_Access (T) or else Is_Exception_Id_Type (T);
      elsif (TI.Kind = TK_Record or else TI.Kind = TK_Protected or else TI.Kind = TK_Task or else TI.Kind = TK_Fat_Subp) then
         return True;
      elsif TI.Kind = TK_Constrained_Array then
         return Type_Needs_Default_Init (Ctx, Array_Component_Type (T));
      end if;
      return False;
   end Type_Needs_Default_Init;

   -- True when record type T has any controlled component inside a variant part (RM 7.6.1(9)).
   function Record_Has_Controlled_Variant (Ctx : Context; T : Node_Id) return Boolean is
      Comps : Comp_Vecs.Vector;
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      Collect_Record_Components (Ctx, T, Comps);
      for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
         declare
            C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
         begin
            if C.In_Variant and then Type_Has_Controlled_Parts (Ctx, C.Comp_Type) then
               return True;
            end if;
         end;
      end loop;
      return False;
   end Record_Has_Controlled_Variant;

   procedure Emit_Abort_Defer (Ctx : Context) is
   begin
      Emit_Call_Or_Invoke (Ctx, "@__ada_abort_defer", "", Nounwind => True);
   end Emit_Abort_Defer;

   procedure Emit_Abort_Undefer (Ctx : Context) is
   begin
      Emit_Call_Or_Invoke (Ctx, "@__ada_abort_undefer", "", Nounwind => False);
   end Emit_Abort_Undefer;

   procedure Emit_Register_Single_Finalizer
     (Ctx        : Context;
      Obj_Ptr    : String;
      Obj_Type   : Node_Id;
      Scope_Mark : String := "");
   procedure Register_Heap_Finalizer
     (Ctx      : Context;
      Acc_Type : Node_Id;
      Heap_Ptr : String;
      Obj_Type : Node_Id);
   procedure Emit_Default_Init_Impl
     (Ctx            : Context;
      Dst_Ptr        : String;
      Dst_Type       : Node_Id;
      Activate_Tasks : Boolean;
      Skip_Fin_Reg   : Boolean;
      Skip_Discs     : Boolean);

   -- =========================================================================
   -- Helper: Emit Expanded Name (Package.Var / Enum / Number / Constant)
   -- =========================================================================

   function Emit_Var_Expr
     (Ctx       : Context;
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
                  Ptr_R_U : Unbounded_String;
               begin
                  if V.Kind = VK_Uncon_Array_Param and then Length (V.Pir_Name) > 0 then
                     Ptr_R_U := V.Pir_Name;
                  else
                     Ptr_R_U := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
                  end if;
                  Res.Kind       := EK_Slice;
                  Res.Reg        := Ptr_R_U;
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
                  if V.NDims > 0 then
                     Res.NDims := V.NDims;
                  else
                     Res.NDims := V_TI.NDims;
                  end if;
                  return Res;
               else
                  declare
                     Vol   : constant String := A95_Containers.Sel_Str (V.Is_Volatile, " [volatile]", "");
                     Ld_R  : constant String := Next_Reg (Ctx.E, "vld");
                     Pir_T : constant String :=
                       A95_Containers.Sel_Str (Length (V.Pir_Type) > 0, To_String (V.Pir_Type), To_String (V_TI.Pir_Type));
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
     (Ctx       : Context;
      Node      : Node_Id;
      Sel_Def   : Node_Id;
      As_LValue : Boolean) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Sel_Decl : Node_Id           := Sel_Def;
      Decl_R   : Node_Rec;
      V        : Var_Info;
      Found_V  : Boolean           := False;
      Res      : Expr_Val;
   begin
      if Node_Valid (Sel_Def) and then Get_Node (Sel_Def).Elem_Kind = A_Defining_Name then
         Sel_Decl := Decl_Of_Def_Name (Sel_Def);
      end if;
      if Node_Valid (Sel_Decl) then
         Decl_R := Get_Node (Sel_Decl);
      end if;
      -- 1. Parameterless function call (e.g. Pkg.Get_Value)
      if Node_Valid (Sel_Decl)
        and then (Decl_R.Decl_Kind = A_Function_Declaration or else Decl_R.Decl_Kind = A_Function_Body_Declaration or else Decl_R.Decl_Kind = A_Function_Renaming_Declaration)
      then
         return A95_CG_Expr.Call.Emit_Subp_Call (Ctx, Node, Is_Func => True);
      end if;

      -- 2. Enumeration literal (e.g. Standard.True, Pkg.Red, ASCII.LF)
      if Node_Valid (Sel_Def)
        and then ((Get_Node (Sel_Def).Def_Name_Kind = A_Defining_Enumeration_Literal or else Get_Node (Sel_Def).Def_Name_Kind = A_Defining_Character_Literal)
                  or else (Node_Valid (Sel_Decl) and then Decl_R.Decl_Kind = An_Enumeration_Literal_Specification))
      then
         declare
            Enum_T : Node_Id := Get_Node (Sel_Def).Sem_Type;
            TI     : Type_Info;
            Val    : Integer_64 := 0;
            Found  : Boolean    := False;
         begin
            if Node_Valid (Rec.Sem_Type) then
               Enum_T := Rec.Sem_Type;
            end if;
            TI := Get_Type_Info (Ctx, Enum_T);
            if Has_Sem (Sel_Def) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Sel_Def);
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
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Node);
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
                  TD : Node_Id := Nil_Node_Id;
               begin
                  if Node_Valid (FT) then
                     TD := Get_Node (FT).C2;
                  end if;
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
        and then (Decl_R.Decl_Kind = An_Integer_Number_Declaration or else Decl_R.Decl_Kind = A_Real_Number_Declaration)
      then
         declare
            T  : Node_Id := Get_Node (Sel_Def).Sem_Type;
            TI : Type_Info;
         begin
            if Node_Valid (Rec.Sem_Type) then
               T := Rec.Sem_Type;
            end if;
            TI := Get_Type_Info (Ctx, T);
            if Has_Sem (Sel_Def) and then Get_Sem (Ctx.Sem, Sel_Def).Has_Static_Val then
               declare
                  SV : constant A95_Univ.Static_Val := Get_Sem (Ctx.Sem, Sel_Def).Static_Val;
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
      Find_Registered_Var (Ctx, Sel_Def, Sel_Decl, V, Found_V);
      if Found_V then
         return Emit_Var_Expr (Ctx, V, As_LValue);
      end if;

      -- Check deferred constant completion (Sem_Body)
      if Node_Valid (Sel_Decl)
        and then Decl_R.Decl_Kind = A_Deferred_Constant_Declaration
        and then Node_Valid (Decl_R.Sem_Body)
      then
         Find_Registered_Var (Ctx, First_Def_Name (Decl_R.Sem_Body), Decl_R.Sem_Body, V, Found_V);
         if Found_V then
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
        and then Get_Sem (Ctx.Sem, Node).Has_Static_Val
      then
         declare
            SV : constant A95_Univ.Static_Val := Get_Sem (Ctx.Sem, Node).Static_Val;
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
         Obj_T   : Node_Id := Nil_Node_Id;
         Sym_Key : Node_Id := Sel_Decl;
      begin
         if Node_Valid (Rec.Sem_Type) then
            Obj_T := Rec.Sem_Type;
         elsif Node_Valid (Sel_Def) and then Node_Valid (Get_Node (Sel_Def).Sem_Type) then
            Obj_T := Get_Node (Sel_Def).Sem_Type;
         end if;
         if Node_Valid (Sel_Def) then
            Sym_Key := Sel_Def;
         end if;
         declare
            TI     : constant Type_Info := Get_Type_Info (Ctx, Obj_T);
            Sym    : constant String    := Global_Var_Sym (Ctx, Sym_Key);
            Addr_R : constant String    := Next_Reg (Ctx.E, "extg");
         begin
            if TI.Kind = TK_Unconstrained_Array then
               declare
                  Desc_Ty : constant String := Get_Arr_Desc_Type (Ctx, Natural'Max (1, TI.NDims));
               begin
                  Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & Desc_Ty);
                  Emit_Inst (Ctx.E, Addr_R & " = addr " & Sym);
                  A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Addr_R, Obj_T, Res);
                  return Res;
               end;
            else
               declare
                  G_Ty_U : Unbounded_String := To_Unbounded_String ("i64");
               begin
                  if Length (TI.Pir_Type) > 0 then
                     G_Ty_U := TI.Pir_Type;
                  elsif TI.Byte_Size > 0 then
                     G_Ty_U := To_Unbounded_String ("[" & Img (TI.Byte_Size) & " x i8]");
                  end if;
                  Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & To_String (G_Ty_U));
                  Emit_Inst (Ctx.E, Addr_R & " = addr " & Sym);
                  if As_LValue or else TI.Kind /= TK_Scalar then
                     if TI.Kind = TK_Fat_Subp then
                        Res.Kind := EK_Fat_Subp;
                     else
                        Res.Kind := EK_Addr;
                     end if;
                     Res.Reg      := To_Unbounded_String (Addr_R);
                     if As_LValue then
                        Res.Pir_Type := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, TI));
                     else
                        Res.Pir_Type := To_Unbounded_String ("ptr");
                     end if;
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
      end;
   end Emit_Expanded_Name;

   -- =========================================================================
   -- Emit_Selected_Component
   -- =========================================================================

   function Emit_Selected_Component
     (Ctx       : Context;
      Node      : Node_Id;
      As_LValue : Boolean := False) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Pfx_Rec  : constant Node_Rec := Get_Node (Rec.C1);
      Sel_Rec  : Node_Rec;
      Sel_Def  : Node_Id           := Rec.Sem_Def;
      Is_Exp   : Boolean           := False;
   begin
      if Node_Valid (Rec.C2) then
         Sel_Rec := Get_Node (Rec.C2);
         if Node_Valid (Sel_Rec.Sem_Def) then
            Sel_Def := Sel_Rec.Sem_Def;
         end if;
      end if;
      -- Detect package/subprogram/block/loop expanded name vs record component selection
      declare
         Sel_Is_Record_Comp : Boolean := False;
      begin
         if Node_Valid (Sel_Def) then
            declare
               SD : Node_Id := Sel_Def;
            begin
               if Get_Node (Sel_Def).Elem_Kind = A_Defining_Name then
                  SD := Decl_Of_Def_Name (Sel_Def);
               end if;
               if Node_Valid (SD) then
                  if (Get_Node (SD).Decl_Kind = A_Component_Declaration or else Get_Node (SD).Decl_Kind = A_Discriminant_Specification) then
                     Sel_Is_Record_Comp := True;
                  else
                     Is_Exp := True;
                  end if;
               end if;
            end;
         end if;

         if Node_Valid (Pfx_Rec.Sem_Def) then
            declare
               PD : Node_Id := Pfx_Rec.Sem_Def;
            begin
               if Get_Node (Pfx_Rec.Sem_Def).Elem_Kind = A_Defining_Name then
                  PD := Decl_Of_Def_Name (Pfx_Rec.Sem_Def);
               end if;
               if Node_Valid (PD) then
                  declare
                     PK : constant Asis.Declaration_Kinds := Get_Node (PD).Decl_Kind;
                  begin
                     if (PK = A_Protected_Type_Declaration or else PK = A_Protected_Body_Declaration or else PK = A_Single_Protected_Declaration or else PK = A_Task_Type_Declaration or else PK = A_Task_Body_Declaration or else PK = A_Single_Task_Declaration)
                       and then Node_Valid (Sel_Def)
                       and then Var_Maps.Contains (Ctx.Vars, Sel_Def)
                     then
                        Is_Exp := True;
                     elsif not Is_Exp and then not Sel_Is_Record_Comp
                       and then (PK = A_Package_Declaration or else PK = A_Package_Body_Declaration or else PK = A_Package_Renaming_Declaration or else PK = A_Package_Instantiation or else PK = A_Generic_Package_Declaration or else PK = A_Procedure_Declaration or else PK = A_Procedure_Body_Declaration or else PK = A_Function_Declaration or else PK = A_Function_Body_Declaration)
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
               Pfx_V : Expr_Val;
            begin
               if As_LValue then
                  Pfx_V := Emit_LValue (Ctx, Rec.C1);
               else
                  Pfx_V := Emit_Expr (Ctx, Rec.C1);
               end if;
               Rec_Ptr  := Pfx_V.Reg;
               if Node_Valid (Pfx_V.Ada_Type) then
                  Rec_Type := Pfx_V.Ada_Type;
               else
                  Rec_Type := Pfx_Type;
               end if;
               if Length (Rec_Ptr) = 0 then
                  if Length (Ctx.Cur_Prot_Reg) > 0 then
                     Rec_Ptr := Ctx.Cur_Prot_Reg;
                  elsif Length (Ctx.Cur_Task_Reg) > 0 then
                     Rec_Ptr := Ctx.Cur_Task_Reg;
                  end if;
               end if;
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
               Sel_Nm_U  : Unbounded_String;
               Cur_Off   : Natural := 0;
               Found_D   : Boolean := False;
               D_Off     : Natural := 0;
               D_Type    : Node_Id := Nil_Node_Id;
            begin
               if Node_Valid (Rec.C2) then
                  Sel_Nm_U := To_Unbounded_String (To_Lower (Name_Text (Sel_Rec.Name)));
               end if;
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
                           DS   : constant Node_Id   := List_Item (DL, I);
                           DSR  : constant Node_Rec  := Get_Node (DS);
                           DT   : constant Node_Id   := Resolve_Component_Type (DS, Nil_Node_Id);
                           DTI  : constant Type_Info := Get_Type_Info (Ctx, DT);
                           DSz  : Natural;
                           DAln : Positive;
                        begin
                           if DSR.Trait_Kind = An_Access_Definition_Trait then
                              DSz  := 8;
                              DAln := 8;
                           else
                              DSz  := Elem_Storage_Size (DTI);
                              DAln := Safe_Align (Elem_Storage_Align (DTI));
                           end if;
                           for J in 1 .. List_Length (DSR.L1) loop
                              declare
                                 DN  : constant Node_Id := List_Item (DSR.L1, J);
                                 Off : constant Natural := ((Cur_Off + DAln - 1) / DAln) * DAln;
                              begin
                                 if (Node_Valid (Comp_Def) and then (DN = Comp_Def or else DS = Comp_Def))
                                   or else (Length (Sel_Nm_U) > 0 and then To_Lower (Name_Text (Get_Node (DN).Name)) = To_String (Sel_Nm_U))
                                 then
                                    Found_D := True;
                                    D_Off   := Off;
                                    if Node_Valid (Rec.Sem_Type) then
                                       D_Type := Rec.Sem_Type;
                                    else
                                       D_Type := DT;
                                    end if;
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
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if Node_Valid (C.Def_Node)
                       and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Sel_Nm
                     then
                        Comp_Def := C.Def_Node;
                        exit;
                     end if;
                  end;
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
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if Node_Valid (C.Def_Node)
                       and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Sel_Nm
                     then
                        Lookup_Field (Ctx, Rec_Type, C.Def_Node, Found, FE);
                        if Found then
                           Comp_Def := C.Def_Node;
                           exit;
                        end if;
                     end if;
                  end;
               end loop;
            end;
         end if;

         -- RM 4.1.3(15): Variant record component access discriminant check
         if Found and then FE.In_Variant and then Ctx.Enable_Checks and then Node_Valid (Comp_Def) then
            declare
               Cur         : Node_Id := Comp_Def;
               Comps_D     : Comp_Vecs.Vector;
               Collected_D : Boolean := False;
            begin
               if Get_Node (Comp_Def).Elem_Kind = A_Defining_Name then
                  Cur := Decl_Of_Def_Name (Comp_Def);
               end if;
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
                                 D_Def   : Node_Id := Nil_Node_Id;
                                 D_Type  : Node_Id := Nil_Node_Id;
                                 D_Found : Boolean := False;
                                 D_FE    : Field_Entry;
                              begin
                                 if Node_Valid (D_Name) then
                                    D_Def := Get_Node (D_Name).Sem_Def;
                                 end if;
                                 if not Collected_D then
                                    Collect_Record_Components (Ctx, Rec_Type, Comps_D);
                                    Collected_D := True;
                                 end if;
                                 if not Node_Valid (D_Def) and then Node_Valid (D_Name) then
                                    declare
                                       Nm : constant String := To_Lower (Name_Text (Get_Node (D_Name).Name));
                                    begin
                                       for CI in 1 .. Natural (Comp_Vecs.Length (Comps_D)) loop
                                          declare
                                             C : constant Comp_Entry := Comp_Vecs.Element (Comps_D, CI);
                                          begin
                                             if C.Is_Disc and then To_Lower (Name_Text (Get_Node (C.Def_Node).Name)) = Nm then
                                                D_Def  := C.Def_Node;
                                                D_Type := C.Comp_Type;
                                                exit;
                                             end if;
                                          end;
                                       end loop;
                                    end;
                                 elsif Node_Valid (D_Def) then
                                    D_Type := Get_Node (D_Def).Sem_Type;
                                    if not Node_Valid (D_Type) then
                                       for CI in 1 .. Natural (Comp_Vecs.Length (Comps_D)) loop
                                          declare
                                             C : constant Comp_Entry := Comp_Vecs.Element (Comps_D, CI);
                                          begin
                                             if C.Is_Disc and then (C.Def_Node = D_Def or else C.Decl_Node = D_Def) then
                                                D_Type := C.Comp_Type;
                                                exit;
                                             end if;
                                          end;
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
                                       Eval_Variant_Choices_Match (Ctx, Cur, To_String (D_Val64), D_Type, Has_Oth, Own_M);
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
                                                      VM   : Unbounded_String;
                                                      OR_R : constant String := Next_Reg (Ctx.E, "vpo");
                                                   begin
                                                      Eval_Variant_Choices_Match (Ctx, VN, To_String (D_Val64), D_Type, Dummy_O, VM);
                                                      Emit_Inst (Ctx.E, OR_R & " = or.i8 " & To_String (Prev_M) & ", " & To_String (VM));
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
            Comp_Type : Node_Id := Nil_Node_Id;
            Comp_TI   : Type_Info;
            F_Ptr     : constant String := Emit_Field_Addr (Ctx, To_String (Rec_Ptr), FE.Byte_Offset);
            Res       : Expr_Val;
         begin
            if Node_Valid (Rec.Sem_Type) then
               Comp_Type := Rec.Sem_Type;
            elsif Node_Valid (Comp_Def) and then Node_Valid (Get_Node (Comp_Def).Sem_Type) then
               Comp_Type := Get_Node (Comp_Def).Sem_Type;
            end if;
            Comp_TI := Get_Type_Info (Ctx, Comp_Type);
            -- Discriminant-dependent / dynamic array component stored inline as @AdaArrDesc,
            -- unless laid out inline as flat bytes by a record representation clause (RM 13.5.1).
            if Comp_TI.Kind = TK_Unconstrained_Array
              or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
            then
               if Found and then Field_Is_Inline_Array (FE, Comp_TI) then
                  declare
                     ND      : constant Positive := Positive'Max (1, Comp_TI.NDims);
                     Elem_T  : constant Node_Id  := Array_Component_Type (Comp_Type);
                     Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                     Elem_Sz : constant Positive := Positive'Max (1, Elem_Storage_Size (Elem_TI));
                     Comp_D  : Node_Id := Nil_Node_Id;
                     Sub_N   : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (Comp_Def) then
                        Comp_D := Decl_Of_Def_Name (Comp_Def);
                     end if;
                     if Node_Valid (Comp_D) and then Node_Valid (Get_Node (Comp_D).C1) then
                        Sub_N := Get_Node (Comp_D).C1;
                        if Get_Node (Sub_N).Def_Kind = A_Component_Definition and then Node_Valid (Get_Node (Sub_N).C1) then
                           Sub_N := Get_Node (Sub_N).C1;
                        end if;
                     end if;
                     Res.Kind     := EK_Slice;
                     Res.Reg      := To_Unbounded_String (F_Ptr);
                     Res.Pir_Type := To_Unbounded_String ("ptr");
                     Res.Ada_Type := Comp_Type;
                     Res.Align    := 1;
                     Res.NDims    := ND;
                     if Node_Valid (Sub_N) and then Get_Node (Sub_N).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (Sub_N).C2)
                       and then Get_Node (Get_Node (Sub_N).C2).Constraint_Kind = An_Index_Constraint
                     then
                        declare
                           IC_L : constant List_Slice := Get_Node (Get_Node (Sub_N).C2).L1;
                        begin
                           for D in 1 .. Positive'Min (ND, List_Length (IC_L)) loop
                              declare
                                 Rng   : constant Node_Id := List_Item (IC_L, D);
                                 Idx_T : constant Node_Id := Array_Index_Type (Comp_Type, D);
                                 Is_U  : Boolean := False;
                                 Pir_T, Lo_R, Hi_R : Unbounded_String;
                              begin
                                 if Node_Valid (Idx_T) then
                                    Is_U := Get_Type_Info (Ctx, Idx_T).Is_Unsigned;
                                 end if;
                                 Emit_Discrete_Range (Ctx, Rng, Pir_T, Lo_R, Hi_R);
                                 Res.First_Regs (D) := To_Unbounded_String
                                   (Emit_Widen_To_I64 (Ctx, To_String (Lo_R), To_String (Pir_T), Is_U));
                                 Res.Last_Regs (D)  := To_Unbounded_String
                                   (Emit_Widen_To_I64 (Ctx, To_String (Hi_R), To_String (Pir_T), Is_U));
                              end;
                           end loop;
                        end;
                     else
                        Res.First_Regs (1) := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i64", "iaf"));
                        Res.Last_Regs (1)  := To_Unbounded_String
                          (Emit_Int_Const (Ctx, Integer_64 (FE.Field_Size / Elem_Sz), "i64", "ial"));
                     end if;
                     return Res;
                  end;
               else
                  A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, F_Ptr, Comp_Type, Res);
                  return Res;
               end if;
            end if;

            if As_LValue then
               Res.Kind     := EK_Addr;
               Res.Reg      := To_Unbounded_String (F_Ptr);
               Res.Pir_Type := To_Unbounded_String (Elem_Storage_Pir_Type (Ctx, Comp_TI));
               Res.Ada_Type := Comp_Type;
               if FE.Has_Explicit_Offset then
                  Res.Align := 1;
               else
                  Res.Align := Safe_Align (Elem_Storage_Align (Comp_TI));
               end if;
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
                     CDecl : Node_Id := Comp_Def;
                  begin
                     if Get_Node (Comp_Def).Elem_Kind = A_Defining_Name then
                        CDecl := Decl_Of_Def_Name (Comp_Def);
                     end if;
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
                     CDecl   : Node_Id := Comp_Def;
                     Sub_Ind : Node_Id := Nil_Node_Id;
                  begin
                     if Get_Node (Comp_Def).Elem_Kind = A_Defining_Name then
                        CDecl := Decl_Of_Def_Name (Comp_Def);
                     end if;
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
                             and then (Get_Node (Get_Node (C1).C2).Constraint_Kind = An_Index_Constraint or else Get_Node (Get_Node (C1).C2).Constraint_Kind = A_Discriminant_Constraint)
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
                           package Saved_D_Vecs is new A95_Containers.Vectors (Positive, Saved_D_Rec);
                           Saved_D : Saved_D_Vecs.Vector;
                        begin
                           Collect_Record_Components (Ctx, Rec_Type, Comps);
                           for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                              declare
                                 C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                              begin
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
                                             if Var_Maps.Contains (Ctx.Vars, C.Def_Node) then
                                                SE.Had_Prev := True;
                                                SE.Prev_Val := Var_Maps.Element (Ctx.Vars, C.Def_Node);
                                             end if;
                                             Saved_D_Vecs.Append (Saved_D, SE);
                                             Var_Maps.Include (Ctx.Vars, C.Def_Node, VI);
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end;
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
                                       if Var_Maps.Contains (Ctx.Vars, Rng_N) then
                                          if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Rng_N) and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Hi, Rng_N) then
                                             Res.First_Regs (D) := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, Rng_N);
                                             Res.Last_Regs (D)  := Node_Str_Maps.Element (Ctx.Dyn_Sub_Hi, Rng_N);
                                          end if;
                                       else
                                          declare
                                             RPir    : Unbounded_String;
                                             RLo     : Unbounded_String;
                                             RHi     : Unbounded_String;
                                             Des_T   : constant Node_Id := Designated_Type (Comp_Type);
                                             Idx_T   : Node_Id := Nil_Node_Id;
                                             Idx_Uns : Boolean := False;
                                          begin
                                             if Node_Valid (Des_T) then
                                                Idx_T := Array_Index_Type (Des_T, D);
                                             end if;
                                             if Node_Valid (Idx_T) then
                                                Idx_Uns := Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                                                  and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep;
                                             end if;
                                             Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                                             if Length (RLo) > 0 and then Length (RHi) > 0 then
                                                declare
                                                   L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RLo), To_String (RPir), Idx_Uns);
                                                   H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RHi), To_String (RPir), Idx_Uns);
                                                begin
                                                   Res.First_Regs (D) := To_Unbounded_String (L64);
                                                   Res.Last_Regs (D)  := To_Unbounded_String (H64);
                                                   Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, Rng_N, To_Unbounded_String (L64));
                                                   Node_Str_Maps.Include (Ctx.Dyn_Sub_Hi, Rng_N, To_Unbounded_String (H64));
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
                                       if Var_Maps.Contains (Ctx.Vars, Assoc_N) then
                                          if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Assoc_N) then
                                             Res.First_Regs (D) := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, Assoc_N);
                                          end if;
                                       else
                                          declare
                                             AR     : constant Node_Rec := Get_Node (Assoc_N);
                                             Expr_N : Node_Id := Assoc_N;
                                          begin
                                             if AR.Elem_Kind = An_Association then
                                                Expr_N := AR.C2;
                                             end if;
                                             declare
                                                EV  : constant Expr_Val  := Emit_Expr (Ctx, Expr_N);
                                                ETI : constant Type_Info := Get_Type_Info (Ctx, EV.Ada_Type);
                                                V64 : constant String    :=
                                                  Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), ETI.Is_Unsigned);
                                             begin
                                                Res.First_Regs (D) := To_Unbounded_String (V64);
                                                Node_Str_Maps.Include (Ctx.Dyn_Sub_Lo, Assoc_N, To_Unbounded_String (V64));
                                             end;
                                          end;
                                       end if;
                                    end;
                                 end loop;
                              end;
                           end if;

                           for SI in 1 .. Natural (Saved_D_Vecs.Length (Saved_D)) loop
                              declare
                                 SE : constant Saved_D_Rec := Saved_D_Vecs.Element (Saved_D, SI);
                              begin
                                 if SE.Had_Prev then
                                    Var_Maps.Include (Ctx.Vars, SE.Key, SE.Prev_Val);
                                 else
                                    Var_Maps.Exclude (Ctx.Vars, SE.Key);
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;
                  end;
               end if;
               return Res;
            end if;

            if Comp_TI.Kind = TK_Scalar then
               declare
                  Empty_FE : Field_Entry;
                  Val_R_U  : Unbounded_String;
               begin
                  if Found then
                     Val_R_U := To_Unbounded_String (Emit_Load_Scalar_Field (Ctx, F_Ptr, FE, Comp_TI, Comp_Type));
                  else
                     Val_R_U := To_Unbounded_String (Emit_Load_Scalar_Field (Ctx, F_Ptr, Empty_FE, Comp_TI, Comp_Type));
                  end if;
                  Res.Kind     := EK_Scalar;
                  Res.Reg      := Val_R_U;
                  Res.Pir_Type := Comp_TI.Pir_Type;
                  Res.Ada_Type := Comp_Type;
                  Res.Align    := Safe_Align (Comp_TI.Align);
                  return Res;
               end;
            else
               if Comp_TI.Kind = TK_Fat_Subp then
                  Res.Kind := EK_Fat_Subp;
               else
                  Res.Kind := EK_Addr;
               end if;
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
     (Ctx        : Context;
      Tmp_Ptr    : String;
      Rec_Type   : Node_Id;
      Assocs     : List_Slice;
      Comps      : Comp_Vecs.Vector;
      All_Comps  : Comp_Vecs.Vector;
      Is_Ext_Agg : Boolean := False)
   is
      N_Comps     : constant Natural := Natural (Comp_Vecs.Length (Comps));
      Assigned    : array (1 .. Natural'Max (1, N_Comps)) of Boolean := (others => False);
      Pos_Idx     : Natural := 0;
      Others_Expr : Node_Id := Nil_Node_Id;

      function Find_Comp_Index (Ch : Node_Id; In_Vec : Comp_Vecs.Vector) return Natural is
         CR     : constant Node_Rec := Get_Node (Ch);
         Ch_Def : constant Node_Id  := CR.Sem_Def;
         Ch_Nm  : constant String   := To_Lower (Name_Text (CR.Name));
      begin
         if Node_Valid (Ch_Def) then
            for K in 1 .. Natural (Comp_Vecs.Length (In_Vec)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (In_Vec, K);
               begin
                  if C.Def_Node = Ch_Def or else C.Decl_Node = Ch_Def then
                     return K;
                  end if;
               end;
            end loop;
         end if;
         for K in 1 .. Natural (Comp_Vecs.Length (In_Vec)) loop
            declare
               C : constant Comp_Entry := Comp_Vecs.Element (In_Vec, K);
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
      -- Track static values and Ctx.Vars bindings for discriminants assigned during this aggregate
      type Disc_Val_Entry is record
         Def_Node : Node_Id := Nil_Node_Id;
         Name_Low : Unbounded_String;
         Has_Val  : Boolean := False;
         Val      : Integer_64 := 0;
         Had_Prev : Boolean := False;
         Prev_Var : Var_Info;
      end record;
      package Disc_Val_Vecs is new A95_Containers.Vectors (Positive, Disc_Val_Entry);
      Disc_Vals : Disc_Val_Vecs.Vector;

      procedure Try_Static_Disc_Val
        (E     : Node_Id;
         Out_V : out Integer_64;
         Ok    : out Boolean;
         Depth : Natural := 0)
      is
         ER : Node_Rec;

         procedure Enum_Pos_Of (Lit_Def : Node_Id; Pos : out Integer_64; Found_P : out Boolean) is
            Def  : Node_Id := Lit_Def;
            Decl : Node_Id;
            TDef : Node_Id;
         begin
            Pos     := 0;
            Found_P := False;
            if not Node_Valid (Def) then
               return;
            end if;
            if Ctx.Sem /= null then
               if Def = Ctx.Sem.Std.False_Lit or else Get_Node (Def).Parent = Ctx.Sem.Std.False_Lit then
                  Pos     := 0;
                  Found_P := True;
                  return;
               elsif Def = Ctx.Sem.Std.True_Lit or else Get_Node (Def).Parent = Ctx.Sem.Std.True_Lit then
                  Pos     := 1;
                  Found_P := True;
                  return;
               end if;
               if Has_Sem (Def) then
                  declare
                     DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Def);
                  begin
                     if DSI.Has_Static_Val and then DSI.Static_Val.Kind = A95_Univ.SV_Enum then
                        Pos     := DSI.Static_Val.Enum_Pos;
                        Found_P := True;
                        return;
                     end if;
                  end;
               end if;
            end if;
            if Get_Node (Def).Elem_Kind = A_Defining_Name then
               Decl := Get_Node (Def).Parent;
            else
               Decl := Def;
               Def  := First_Def_Name (Decl);
            end if;
            if Node_Valid (Decl) and then Get_Node (Decl).Decl_Kind = An_Enumeration_Literal_Specification then
               TDef := Get_Node (Decl).Parent;
               if Node_Valid (TDef)
                 and then Get_Node (TDef).Def_Kind = A_Type_Definition
                 and then Get_Node (TDef).Type_Kind = An_Enumeration_Type_Definition
               then
                  declare
                     Lits : constant List_Slice := Get_Node (TDef).L1;
                  begin
                     for I in 1 .. List_Length (Lits) loop
                        declare
                           Item : constant Node_Id := List_Item (Lits, I);
                        begin
                           if Item = Decl or else First_Def_Name (Item) = Def then
                              Pos     := Integer_64 (I - 1);
                              Found_P := True;
                              return;
                           end if;
                        end;
                     end loop;
                  end;
               end if;
            end if;
         end Enum_Pos_Of;
      begin
         Out_V := 0;
         Ok    := False;
         if not Node_Valid (E) or else Depth > 16 then
            return;
         end if;
         if Ctx.Sem /= null and then Has_Sem (E) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, E);
            begin
               if SI.Has_Static_Val then
                  if SI.Static_Val.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val) then
                     Out_V := A95_Univ.To_I64 (SI.Static_Val.Int_Val);
                     Ok    := True;
                     return;
                  elsif SI.Static_Val.Kind = A95_Univ.SV_Enum then
                     Out_V := SI.Static_Val.Enum_Pos;
                     Ok    := True;
                     return;
                  end if;
               end if;
            end;
         end if;
         ER := Get_Node (E);
         if ER.Elem_Kind = An_Expression then
            if ER.Expr_Kind = An_Integer_Literal then
               begin
                  Out_V := Integer_64'Value (Name_Text (ER.Name));
                  Ok    := True;
                  return;
               exception
                  when others => return;
               end;
            elsif ER.Expr_Kind = A_Character_Literal then
               declare
                  Txt : constant String := Name_Text (ER.Name);
               begin
                  if Txt'Length >= 3 and then Txt (Txt'First) = ''' then
                     Out_V := Integer_64 (Character'Pos (Txt (Txt'First + 1)));
                     Ok    := True;
                     return;
                  end if;
               end;
            elsif (ER.Expr_Kind = An_Enumeration_Literal or else ER.Expr_Kind = An_Identifier) then
               if Node_Valid (ER.Sem_Def) then
                  declare
                     Ep_Ok : Boolean := False;
                  begin
                     Enum_Pos_Of (ER.Sem_Def, Out_V, Ep_Ok);
                     if Ep_Ok then
                        Ok := True;
                        return;
                     end if;
                  end;
                  declare
                     Decl : constant Node_Id := Decl_Of_Def_Name (ER.Sem_Def);
                  begin
                     if Node_Valid (Decl) then
                        if Ctx.Sem /= null and then Has_Sem (Decl) then
                           declare
                              DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Decl);
                           begin
                              if DSI.Has_Static_Val then
                                 if DSI.Static_Val.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (DSI.Static_Val.Int_Val) then
                                    Out_V := A95_Univ.To_I64 (DSI.Static_Val.Int_Val);
                                    Ok    := True;
                                    return;
                                 elsif DSI.Static_Val.Kind = A95_Univ.SV_Enum then
                                    Out_V := DSI.Static_Val.Enum_Pos;
                                    Ok    := True;
                                    return;
                                 end if;
                              end if;
                           end;
                        end if;
                        if (Get_Node (Decl).Decl_Kind = A_Constant_Declaration or else Get_Node (Decl).Decl_Kind = An_Integer_Number_Declaration)
                          and then Node_Valid (Get_Node (Decl).C2)
                        then
                           Try_Static_Disc_Val (Get_Node (Decl).C2, Out_V, Ok, Depth + 1);
                           return;
                        end if;
                     end if;
                  end;
               end if;
               declare
                  Nm : constant String := To_Lower (Name_Text (ER.Name));
               begin
                  if Nm = "false" then
                     Out_V := 0;
                     Ok    := True;
                     return;
                  elsif Nm = "true" then
                     Out_V := 1;
                     Ok    := True;
                     return;
                  end if;
               end;
            elsif ER.Expr_Kind = A_Parenthesized_Expression then
               Try_Static_Disc_Val (ER.C1, Out_V, Ok, Depth + 1);
               return;
            elsif ER.Expr_Kind = A_Function_Call and then List_Length (ER.L1) = 1
              and then Node_Valid (ER.C1)
            then
               declare
                  Op     : constant String := To_Lower (Name_Text (Get_Node (ER.C1).Name));
                  A1     : constant Node_Id := Get_Node (List_Item (ER.L1, 1)).C2;
                  Sub_V  : Integer_64 := 0;
                  Sub_Ok : Boolean    := False;
               begin
                  if Op = """-""" then
                     Try_Static_Disc_Val (A1, Sub_V, Sub_Ok, Depth + 1);
                     if Sub_Ok then
                        Out_V := -Sub_V;
                        Ok    := True;
                        return;
                     end if;
                  elsif Op = """+""" then
                     Try_Static_Disc_Val (A1, Sub_V, Sub_Ok, Depth + 1);
                     if Sub_Ok then
                        Out_V := Sub_V;
                        Ok    := True;
                        return;
                     end if;
                  end if;
               end;
            end if;
         end if;
      end Try_Static_Disc_Val;

      function Choice_Matches_Val (Ch : Node_Id; V : Integer_64) return Boolean is
         CR     : constant Node_Rec := Get_Node (Ch);
         Lo, Hi : Integer_64 := 0;
         Lo_Ok  : Boolean := False;
         Hi_Ok  : Boolean := False;
      begin
         if CR.Elem_Kind = A_Definition and then CR.Def_Kind = An_Others_Choice then
            return True;
         elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Discrete_Range then
            if Asis."=" (CR.Disc_Range_Kind, Asis.A_Discrete_Simple_Expression_Range) then
               Try_Static_Disc_Val (CR.C1, Lo, Lo_Ok);
               Try_Static_Disc_Val (CR.C2, Hi, Hi_Ok);
               if Lo_Ok and then Hi_Ok then
                  return V >= Lo and then V <= Hi;
               end if;
            end if;
         elsif CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Constraint
           and then CR.Constraint_Kind = A_Range_Attribute_Reference
         then
            return False;
         else
            Try_Static_Disc_Val (Ch, Lo, Lo_Ok);
            if Lo_Ok then
               return V = Lo;
            end if;
         end if;
         return False;
      end Choice_Matches_Val;

      function Variant_Matches_Disc (Var_N : Node_Id; VP_N : Node_Id) return Boolean is
         VPR     : constant Node_Rec := Get_Node (VP_N);
         D_Name  : constant Node_Id  := VPR.C1;
         D_Def   : Node_Id           := Nil_Node_Id;
         D_Low_U : Unbounded_String;
         Have_D  : Boolean := False;
         D_Val   : Integer_64 := 0;
      begin
         if Node_Valid (D_Name) then
            D_Def   := Get_Node (D_Name).Sem_Def;
            D_Low_U := To_Unbounded_String (To_Lower (Name_Text (Get_Node (D_Name).Name)));
         end if;
         for DVI in 1 .. Natural (Disc_Val_Vecs.Length (Disc_Vals)) loop
            declare
               DV : constant Disc_Val_Entry := Disc_Val_Vecs.Element (Disc_Vals, DVI);
            begin
               if DV.Has_Val
                 and then ((Node_Valid (D_Def) and then DV.Def_Node = D_Def)
                           or else (Length (D_Low_U) > 0 and then To_String (DV.Name_Low) = To_String (D_Low_U)))
               then
                  Have_D := True;
                  D_Val  := DV.Val;
                  exit;
               end if;
            end;
         end loop;
         if not Have_D then
            return True; -- unknown discriminant value: cannot rule out
         end if;
         -- Find which variant in VP_N matches D_Val (first matching, or others if none matched)
         declare
            Others_Var : Node_Id := Nil_Node_Id;
         begin
            for V in 1 .. List_Length (VPR.L1) loop
               declare
                  VN  : constant Node_Id  := List_Item (VPR.L1, V);
                  VR  : constant Node_Rec := Get_Node (VN);
               begin
                  for K in 1 .. List_Length (VR.L1) loop
                     declare
                        Ch : constant Node_Id := List_Item (VR.L1, K);
                     begin
                        if Get_Node (Ch).Elem_Kind = A_Definition
                          and then Get_Node (Ch).Def_Kind = An_Others_Choice
                        then
                           Others_Var := VN;
                        elsif Choice_Matches_Val (Ch, D_Val) then
                           return VN = Var_N;
                        end if;
                     end;
                  end loop;
               end;
            end loop;
            if Node_Valid (Others_Var) then
               return Others_Var = Var_N;
            end if;
            return False;
         end;
      end Variant_Matches_Disc;

      function Is_Pos_Comp_Active (C : Comp_Entry) return Boolean is
         Cur : Node_Id := C.Decl_Node;
      begin
         if not C.In_Variant or else not Node_Valid (Cur) then
            return True;
         end if;
         for Depth in 1 .. 16 loop
            Cur := Get_Node (Cur).Parent;
            exit when not Node_Valid (Cur);
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Variant then
                  declare
                     VP : constant Node_Id := CR.Parent;
                  begin
                     if Node_Valid (VP) and then Get_Node (VP).Def_Kind = A_Variant_Part then
                        if not Variant_Matches_Disc (Cur, VP) then
                           return False;
                        end if;
                     end if;
                  end;
               elsif CR.Elem_Kind = A_Declaration then
                  exit;
               end if;
            end;
         end loop;
         return True;
      end Is_Pos_Comp_Active;

      Parent_Disc_Done  : Boolean := False;
      Parent_Disc_Added : Node_Vecs.Vector;

      procedure Ensure_Derived_Parent_Discs (Force : Boolean := False) is
         Own_Rec : constant Node_Id := Unwrap_Record_Decl (Rec_Type);
      begin
         if Parent_Disc_Done then
            return;
         end if;
         if not Force then
            for K in 1 .. N_Comps loop
               if Comp_Vecs.Element (Comps, K).Is_Disc
                 and then Comp_Vecs.Element (Comps, K).Owner_Rec = Own_Rec
                 and then not Assigned (K)
               then
                  return;
               end if;
            end loop;
         end if;
         Parent_Disc_Done := True;
         -- For extension aggregates, Tmp_Ptr holds Anc_Val's discriminants which must remain
         -- intact for RM 4.3.2(8) verification in Emit_Extension_Aggregate; only bind in Ctx.Vars!
         Bind_Parent_Disc_Aliases
           (Ctx, Rec_Type, Parent_Disc_Added,
            Store_Ptr => A95_Containers.Sel_Str (Is_Ext_Agg, "", Tmp_Ptr));
      end Ensure_Derived_Parent_Discs;

      procedure Bind_Assigned_Disc (Comp : Comp_Entry; Val_Expr : Node_Id) is
         Found : Boolean;
         FE    : Field_Entry;
         DV    : Disc_Val_Entry;
      begin
         if not Comp.Is_Disc or else not Node_Valid (Comp.Def_Node) then
            return;
         end if;
         DV.Def_Node := Comp.Def_Node;
         DV.Name_Low := To_Unbounded_String (To_Lower (Name_Text (Get_Node (Comp.Def_Node).Name)));
         Try_Static_Disc_Val (Val_Expr, DV.Val, DV.Has_Val);
         Lookup_Field (Ctx, Rec_Type, Comp.Def_Node, Found, FE);
         if Found then
            declare
               DTI  : constant Type_Info := Get_Type_Info (Ctx, Comp.Comp_Type);
               DP   : constant String    := Emit_Field_Addr (Ctx, Tmp_Ptr, FE.Byte_Offset);
               ValR : constant String    := Emit_Load_Scalar_Field (Ctx, DP, FE, DTI, Comp.Comp_Type);
               VI   : Var_Info;
            begin
               VI.Kind     := VK_Param_Val;
               VI.Pir_Name := To_Unbounded_String (ValR);
               VI.Pir_Type := DTI.Pir_Type;
               VI.Ada_Type := Comp.Comp_Type;
               VI.Align    := Safe_Align (DTI.Align);
               if Var_Maps.Contains (Ctx.Vars, Comp.Def_Node) then
                  DV.Had_Prev := True;
                  DV.Prev_Var := Var_Maps.Element (Ctx.Vars, Comp.Def_Node);
               end if;
               Var_Maps.Include (Ctx.Vars, Comp.Def_Node, VI);
            end;
         end if;
         Disc_Val_Vecs.Append (Disc_Vals, DV);
      end Bind_Assigned_Disc;

      procedure Store_Assoc_Into_Component (Comp : Comp_Entry; As_N, Val_Expr : Node_Id) is
      begin
         if not Comp.Is_Disc then
            Ensure_Derived_Parent_Discs;
         end if;
         if Comp.Is_Disc and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, As_N) then
            declare
               Found   : Boolean;
               FE      : Field_Entry;
               Comp_TI : constant Type_Info := Get_Type_Info (Ctx, Comp.Comp_Type);
               CV      : constant String    :=
                 Emit_Int_Convert
                   (Ctx, To_String (Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, As_N)), "i64",
                    To_String (Comp_TI.Pir_Type), Comp_TI.Is_Unsigned);
            begin
               Lookup_Field (Ctx, Rec_Type, Comp.Def_Node, Found, FE);
               if Found then
                  Emit_Store_Scalar_Field (Ctx, Emit_Field_Addr (Ctx, Tmp_Ptr, FE.Byte_Offset), FE, CV, Comp_TI);
                  Bind_Assigned_Disc (Comp, Val_Expr);
                  return;
               end if;
            end;
         end if;
         Store_Expr_Into_Component (Ctx, Tmp_Ptr, Rec_Type, Comp, Val_Expr);
         Bind_Assigned_Disc (Comp, Val_Expr);
      end Store_Assoc_Into_Component;
      Pos_Disc_Done : Natural := 0;
   begin
      -- RM 4.3.1(17): Evaluate and store ALL discriminant associations BEFORE any
      -- non-discriminant component associations so discriminant-dependent component
      -- constraints (e.g. `(REC => "ABC", A => 5)` where `REC : STRING (3 .. A)`)
      -- see the aggregate's discriminant values in Tmp_Ptr and Ctx.Vars!

      -- Pass 1a: Positional discriminant associations (always precede non-discriminants)
      for I in 1 .. List_Length (Assocs) loop
         declare
            As_N : constant Node_Id  := List_Item (Assocs, I);
            As_R : constant Node_Rec := Get_Node (As_N);
            CLen : constant Natural  := List_Length (As_R.L1);
         begin
            exit when CLen /= 0;
            exit when Pos_Idx + 1 > N_Comps or else not Comp_Vecs.Element (Comps, Pos_Idx + 1).Is_Disc;
            Pos_Idx       := Pos_Idx + 1;
            Pos_Disc_Done := I;
            Assigned (Pos_Idx) := True;
            Store_Assoc_Into_Component (Comp_Vecs.Element (Comps, Pos_Idx), As_N, As_R.C2);
         end;
      end loop;

      -- Pass 1b: Named discriminant associations (and record `others => Expr`)
      for I in 1 .. List_Length (Assocs) loop
         declare
            As_N : constant Node_Id  := List_Item (Assocs, I);
            As_R : constant Node_Rec := Get_Node (As_N);
            CLen : constant Natural  := List_Length (As_R.L1);
         begin
            if CLen > 0 then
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
                              if Comp_Vecs.Element (Comps, Idx).Is_Disc then
                                 Assigned (Idx) := True;
                                 Store_Assoc_Into_Component (Comp_Vecs.Element (Comps, Idx), As_N, As_R.C2);
                              end if;
                           else
                              declare
                                 AIdx : constant Natural := Find_Comp_Index (Ch, All_Comps);
                              begin
                                 if AIdx > 0 and then Comp_Vecs.Element (All_Comps, AIdx).Is_Disc then
                                    Store_Assoc_Into_Component (Comp_Vecs.Element (All_Comps, AIdx), As_N, As_R.C2);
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

      -- Pass 1c: Populate any unassigned discriminants from `others => Expr`
      if Node_Valid (Others_Expr) then
         for K in 1 .. N_Comps loop
            if not Assigned (K) and then Comp_Vecs.Element (Comps, K).Is_Disc then
               Assigned (K) := True;
               Store_Assoc_Into_Component (Comp_Vecs.Element (Comps, K), Others_Expr, Others_Expr);
            end if;
         end loop;
      end if;

      Ensure_Derived_Parent_Discs (Force => True);

      -- Pass 2: Non-discriminant component associations (positional then named)
      for I in 1 .. List_Length (Assocs) loop
         declare
            As_N : constant Node_Id  := List_Item (Assocs, I);
            As_R : constant Node_Rec := Get_Node (As_N);
            CLen : constant Natural  := List_Length (As_R.L1);
         begin
            if CLen = 0 then
               if I > Pos_Disc_Done then
                  -- Positional non-discriminant component association: skip inactive variant components
                  Pos_Idx := Pos_Idx + 1;
                  while Pos_Idx <= N_Comps and then not Is_Pos_Comp_Active (Comp_Vecs.Element (Comps, Pos_Idx)) loop
                     Pos_Idx := Pos_Idx + 1;
                  end loop;
                  if Pos_Idx <= N_Comps then
                     Assigned (Pos_Idx) := True;
                     Store_Assoc_Into_Component (Comp_Vecs.Element (Comps, Pos_Idx), As_N, As_R.C2);
                  end if;
               end if;
            else
               for J in 1 .. CLen loop
                  declare
                     Ch : constant Node_Id := List_Item (As_R.L1, J);
                  begin
                     if Get_Node (Ch).Def_Kind /= An_Others_Choice then
                        declare
                           Idx : constant Natural := Find_Comp_Index (Ch, Comps);
                        begin
                           if Idx > 0 then
                              if not Comp_Vecs.Element (Comps, Idx).Is_Disc then
                                 Assigned (Idx) := True;
                                 Store_Assoc_Into_Component (Comp_Vecs.Element (Comps, Idx), As_N, As_R.C2);
                              end if;
                           else
                              declare
                                 AIdx : constant Natural := Find_Comp_Index (Ch, All_Comps);
                              begin
                                 if AIdx > 0 and then not Comp_Vecs.Element (All_Comps, AIdx).Is_Disc then
                                    Store_Assoc_Into_Component (Comp_Vecs.Element (All_Comps, AIdx), As_N, As_R.C2);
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
                  C : constant Comp_Entry := Comp_Vecs.Element (Comps, K);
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
                  if Comp_Vecs.Element (Comps, K).Def_Node = Def_N then
                     return Assigned (K);
                  end if;
               end loop;
               return False;
            end Is_Comp_Assigned;

            procedure On_Others_Var_Comp (C : Comp_Entry) is
            begin
               if not Is_Comp_Assigned (C.Def_Node) then
                  Store_Expr_Into_Component (Ctx, Tmp_Ptr, Rec_Type, C, Others_Expr);
               end if;
            end On_Others_Var_Comp;

            procedure Walk_Others_Vars is new Walk_Record_Variants (On_Others_Var_Comp);
         begin
            Walk_Others_Vars (Ctx, Rec_Type, Tmp_Ptr, Rec_Type, All_Comps, "ov");
         end;
      end if;

      -- Restore Ctx.Vars bindings for discriminants bound during this aggregate
      for PI in 1 .. Natural (Node_Vecs.Length (Parent_Disc_Added)) loop
         Var_Maps.Exclude (Ctx.Vars, Node_Vecs.Element (Parent_Disc_Added, PI));
      end loop;
      for I in reverse 1 .. Natural (Disc_Val_Vecs.Length (Disc_Vals)) loop
         declare
            DV : constant Disc_Val_Entry := Disc_Val_Vecs.Element (Disc_Vals, I);
         begin
            if Node_Valid (DV.Def_Node) then
               if DV.Had_Prev then
                  Var_Maps.Include (Ctx.Vars, DV.Def_Node, DV.Prev_Var);
               elsif Var_Maps.Contains (Ctx.Vars, DV.Def_Node) then
                  Var_Maps.Delete (Ctx.Vars, DV.Def_Node);
               end if;
            end if;
         end;
      end loop;
   end Populate_Record_Assocs;

   -- =========================================================================
   -- Emit_Record_Aggregate
   -- =========================================================================

   function Emit_Record_Aggregate
     (Ctx         : Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec      : constant Node_Rec := Get_Node (Node);
      Rec_T    : Node_Id           := Rec.Sem_Type;
      Rec_TI   : Type_Info;
      Alloc_Sz : Positive          := 1;
      Alloc_Al : Positive          := 1;
      Tmp_Ptr  : constant String   := Next_Reg (Ctx.E, "ragg");
      Comps    : Comp_Vecs.Vector;
      Res      : Expr_Val;
   begin
      if Node_Valid (Target_Type) then
         Rec_T := Target_Type;
      end if;
      Rec_TI   := Get_Type_Info (Ctx, Rec_T);
      Alloc_Sz := Positive'Max (1, Rec_TI.Byte_Size);
      Alloc_Al := Safe_Align (Rec_TI.Align);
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
            for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
               begin
                  if not C.Is_Disc and then not C.In_Variant
                    and then Node_Valid (C.Comp_Type) and then Is_Access (C.Comp_Type)
                    and then Node_Valid (Component_Subtype_Indication (C))
                  then
                     Has_Disc_Acc := True;
                     exit;
                  end if;
               end;
            end loop;
            if Has_Disc_Acc then
               declare
                  type Saved_D_Rec is record
                     Key      : Node_Id := Nil_Node_Id;
                     Had_Prev : Boolean := False;
                     Prev_Val : Var_Info;
                  end record;
                  package Saved_D_Vecs is new A95_Containers.Vectors (Positive, Saved_D_Rec);
                  Saved_D : Saved_D_Vecs.Vector;
               begin
                  for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                     declare
                        C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                     begin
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
                                    if Var_Maps.Contains (Ctx.Vars, C.Def_Node) then
                                       SE.Had_Prev := True;
                                       SE.Prev_Val := Var_Maps.Element (Ctx.Vars, C.Def_Node);
                                    end if;
                                    Saved_D_Vecs.Append (Saved_D, SE);
                                    Var_Maps.Include (Ctx.Vars, C.Def_Node, VI);
                                 end;
                              end if;
                           end;
                        end if;
                     end;
                  end loop;
                  for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                     declare
                        C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                     begin
                        if not C.Is_Disc and then not C.In_Variant then
                           Emit_Check_Access_Comp_Compat (Ctx, C);
                        end if;
                     end;
                  end loop;
                  for SI in 1 .. Natural (Saved_D_Vecs.Length (Saved_D)) loop
                     declare
                        SE : constant Saved_D_Rec := Saved_D_Vecs.Element (Saved_D, SI);
                     begin
                        if SE.Had_Prev then
                           Var_Maps.Include (Ctx.Vars, SE.Key, SE.Prev_Val);
                        else
                           Var_Maps.Exclude (Ctx.Vars, SE.Key);
                        end if;
                     end;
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
     (Ctx         : Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec       : constant Node_Rec := Get_Node (Node);
      Rec_T     : Node_Id           := Rec.Sem_Type;
      Rec_TI    : Type_Info;
      Alloc_Sz  : Positive          := 1;
      Alloc_Al  : Positive          := 1;
      Tmp_Ptr   : constant String   := Next_Reg (Ctx.E, "eagg");
      Anc_Node  : constant Node_Id  := Rec.C1;
      Anc_Type  : Node_Id           := Nil_Node_Id;
      Is_Sub_M  : Boolean           := False;
      Ext_Comps : Comp_Vecs.Vector;
      All_Comps : Comp_Vecs.Vector;
      Res       : Expr_Val;
   begin
      if Node_Valid (Target_Type) then
         Rec_T := Target_Type;
      end if;
      Rec_TI   := Get_Type_Info (Ctx, Rec_T);
      Alloc_Sz := Positive'Max (1, Rec_TI.Byte_Size);
      Alloc_Al := Safe_Align (Rec_TI.Align);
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
                  AD : Node_Id := A_Def;
               begin
                  if Get_Node (A_Def).Elem_Kind = A_Defining_Name then
                     AD := Decl_Of_Def_Name (A_Def);
                  end if;
                  if Node_Valid (AD) and then (Get_Node (AD).Decl_Kind in Asis.A_Type_Declaration or else Get_Node (AD).Decl_Kind = A_Subtype_Declaration) then
                     Is_Sub_M := True;
                     Anc_Type := AD;
                  end if;
               end;
            end if;

            if not Is_Sub_M then
               declare
                  Anc_Val : constant Expr_Val := Emit_Expr (Ctx, Anc_Node);
               begin
                  if Node_Valid (Anc_Val.Ada_Type) then
                     Anc_Type := Anc_Val.Ada_Type;
                  else
                     Anc_Type := AR.Sem_Type;
                  end if;
                  Emit_Copy_Composite_Impl
                    (Ctx, Tmp_Ptr, Anc_Val, Anc_Type,
                     Is_Assign    => False,
                     Register_Fin => False,
                     Skip_Adjust  => Is_Pure_Aggregate_Expr (Ctx, Anc_Node));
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
         Populate_Record_Assocs (Ctx, Tmp_Ptr, Rec_T, Rec.L1, Ext_Comps, All_Comps, Is_Ext_Agg => True);
      end if;

      -- RM 4.3.2(8): Bind Rec_T's discriminants, verify/propagate ancestor discriminant
      -- constraints (for both subtype-mark and expression ancestor parts across any
      -- number of derivation generations), and default-init subtype-mark ancestor parts
      -- AFTER discriminants are in place so discriminant-dependent components see them!
      if Node_Valid (Anc_Type) then
         declare
            Own_Comps : Comp_Vecs.Vector;
            Added     : Node_Vecs.Vector;
            Cur       : Node_Id := Unwrap_Record_Decl (Rec_T);
            Anc_Full  : constant Node_Id := Unwrap_Record_Decl (Anc_Type);
            Depth     : Natural := 0;
         begin
            -- Bind Rec_T's own discriminants from Tmp_Ptr
            Collect_Record_Components (Ctx, Rec_T, Own_Comps);
            for OCI in 1 .. Natural (Comp_Vecs.Length (Own_Comps)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (Own_Comps, OCI);
               begin
                  if C.Is_Disc and then Node_Valid (C.Def_Node) and then not Var_Maps.Contains (Ctx.Vars, C.Def_Node) then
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
                           begin
                              VI.Kind     := VK_Param_Val;
                              VI.Pir_Name := To_Unbounded_String (ValR);
                              VI.Pir_Type := DTI.Pir_Type;
                              VI.Ada_Type := C.Comp_Type;
                              VI.Align    := Safe_Align (DTI.Align);
                              Var_Maps.Include (Ctx.Vars, C.Def_Node, VI);
                              Node_Vecs.Append (Added, C.Def_Node);
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;

            -- Walk derivation chain from Rec_T up to Anc_Full (and beyond if subtype-mark):
            -- evaluate each constrained parent discriminant, store into Tmp_Ptr (if subtype-mark
            -- OR if PT is an intermediate extension strictly below Anc_Full not populated by Anc_Val),
            -- or check equality with Anc_Val's discriminant in Tmp_Ptr (if PT is Anc_Full or above).
            declare
               Reached_Anc : Boolean := False;
            begin
            while Node_Valid (Cur) and then Depth < 32 loop
               declare
                  CR : constant Node_Rec := Get_Node (Cur);
                  PT : constant Node_Id  := Get_Parent_Record_Type (Ctx, Cur);
               begin
                  if Node_Valid (PT) and then Node_Valid (CR.C2) then
                     declare
                        TD            : constant Node_Rec := Get_Node (CR.C2);
                        PT_In_Anc_Val : constant Boolean  := Reached_Anc or else (PT = Anc_Full);
                     begin
                        if TD.Def_Kind = A_Type_Definition
                          and then (TD.Type_Kind = A_Derived_Type_Definition or else TD.Type_Kind = A_Derived_Record_Extension_Definition)
                          and then Node_Valid (TD.C1)
                          and then Get_Node (TD.C1).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (TD.C1).C2)
                          and then Get_Node (Get_Node (TD.C1).C2).Constraint_Kind = A_Discriminant_Constraint
                        then
                           declare
                              DC_Assocs : constant List_Slice := Get_Node (Get_Node (TD.C1).C2).L1;
                              P_Comps   : Comp_Vecs.Vector;
                              P_Discs   : Comp_Vecs.Vector;
                              Pos_K     : Natural := 0;
                           begin
                              Collect_Record_Components (Ctx, PT, P_Comps);
                              for PCI in 1 .. Natural (Comp_Vecs.Length (P_Comps)) loop
                                 if Comp_Vecs.Element (P_Comps, PCI).Is_Disc then
                                    Comp_Vecs.Append (P_Discs, Comp_Vecs.Element (P_Comps, PCI));
                                 end if;
                              end loop;
                              for I in 1 .. List_Length (DC_Assocs) loop
                                 declare
                                    A_N    : constant Node_Id  := List_Item (DC_Assocs, I);
                                    A_R    : constant Node_Rec := Get_Node (A_N);
                                    Expr_N : Node_Id           := A_N;
                                    procedure Handle_Parent_Disc (PD : Comp_Entry) is
                                       DTI     : constant Type_Info := Get_Type_Info (Ctx, PD.Comp_Type);
                                       EV      : constant Expr_Val  := Emit_Expr (Ctx, Expr_N, PD.Comp_Type);
                                       Exp_R_U : Unbounded_String;
                                       PF      : Boolean;
                                       PFE     : Field_Entry;
                                    begin
                                       if Length (EV.Reg) > 0 then
                                          Exp_R_U := To_Unbounded_String
                                            (Emit_Typed_Scalar_Convert
                                               (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                                                PD.Comp_Type, To_String (DTI.Pir_Type), Check_Range => Ctx.Enable_Checks));
                                       end if;
                                       if Length (Exp_R_U) = 0 or else not Node_Valid (PD.Def_Node) then
                                          return;
                                       end if;
                                       declare
                                          Exp_R : constant String := To_String (Exp_R_U);
                                          VI    : Var_Info;
                                       begin
                                          if not Var_Maps.Contains (Ctx.Vars, PD.Def_Node) then
                                             Node_Vecs.Append (Added, PD.Def_Node);
                                          end if;
                                          VI.Kind     := VK_Param_Val;
                                          VI.Pir_Name := Exp_R_U;
                                          VI.Pir_Type := DTI.Pir_Type;
                                          VI.Ada_Type := PD.Comp_Type;
                                          VI.Align    := Safe_Align (DTI.Align);
                                          Var_Maps.Include (Ctx.Vars, PD.Def_Node, VI);
                                          Lookup_Field (Ctx, Rec_T, PD.Def_Node, PF, PFE);
                                          if not PF then
                                             Lookup_Field (Ctx, Anc_Full, PD.Def_Node, PF, PFE);
                                          end if;
                                          if PF then
                                             declare
                                                FP : constant String := Emit_Field_Addr (Ctx, Tmp_Ptr, PFE.Byte_Offset);
                                             begin
                                                if Is_Sub_M or else not PT_In_Anc_Val then
                                                   Emit_Store_Scalar_Field (Ctx, FP, PFE, Exp_R, DTI);
                                                elsif Ctx.Enable_Checks then
                                                   -- Ancestor expression: check Anc_Val's discriminant equals expected!
                                                   declare
                                                      Act_R : constant String := Emit_Load_Scalar_Field (Ctx, FP, PFE, DTI, PD.Comp_Type);
                                                      Neq   : constant String := Next_Reg (Ctx.E, "edne");
                                                   begin
                                                      Emit_Inst (Ctx.E, Neq & " = cmp_ne." & To_String (DTI.Pir_Type) & " " & Act_R & ", " & Exp_R);
                                                      Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                                   end;
                                                end if;
                                             end;
                                          end if;
                                       end;
                                    end Handle_Parent_Disc;
                                 begin
                                    if A_R.Elem_Kind = An_Association then
                                       Expr_N := A_R.C2;
                                    end if;
                                    if A_R.Elem_Kind = An_Association and then List_Length (A_R.L1) > 0 then
                                       for S in 1 .. List_Length (A_R.L1) loop
                                          declare
                                             Want : constant String := To_Lower (Name_Text (Get_Node (List_Item (A_R.L1, S)).Name));
                                          begin
                                             for PDI in 1 .. Natural (Comp_Vecs.Length (P_Discs)) loop
                                                declare
                                                   PD : constant Comp_Entry := Comp_Vecs.Element (P_Discs, PDI);
                                                begin
                                                   if Node_Valid (PD.Def_Node)
                                                     and then To_Lower (Name_Text (Get_Node (PD.Def_Node).Name)) = Want
                                                   then
                                                      Handle_Parent_Disc (PD);
                                                      exit;
                                                   end if;
                                                end;
                                             end loop;
                                          end;
                                       end loop;
                                    else
                                       Pos_K := Pos_K + 1;
                                       if Pos_K <= Natural (Comp_Vecs.Length (P_Discs)) then
                                          Handle_Parent_Disc (Comp_Vecs.Element (P_Discs, Pos_K));
                                       end if;
                                    end if;
                                 end;
                              end loop;
                           end;
                        end if;
                     end;
                  end if;
                  if PT = Anc_Full then
                     Reached_Anc := True;
                  end if;
                  exit when Cur = Anc_Full and then not Is_Sub_M;
                  Cur   := PT;
                  Depth := Depth + 1;
               end;
            end loop;
            end;

            if Is_Sub_M then
               -- RM 4.3.2(8): If Anc_Type is a constrained subtype (e.g. `subtype ST is DT (3)`),
               -- check that the constrained discriminants match the values established above!
               if Ctx.Enable_Checks
                 and then Get_Node (Anc_Type).Elem_Kind = A_Declaration
                 and then Get_Node (Anc_Type).Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (Get_Node (Anc_Type).C2)
                 and then Get_Node (Get_Node (Anc_Type).C2).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Get_Node (Anc_Type).C2).C2)
                 and then Get_Node (Get_Node (Get_Node (Anc_Type).C2).C2).Constraint_Kind = A_Discriminant_Constraint
               then
                  declare
                     SC_Assocs : constant List_Slice := Get_Node (Get_Node (Get_Node (Anc_Type).C2).C2).L1;
                     A_Comps   : Comp_Vecs.Vector;
                     A_Discs   : Comp_Vecs.Vector;
                     Pos_K     : Natural := 0;
                  begin
                     Collect_Record_Components (Ctx, Anc_Full, A_Comps);
                     for ACI in 1 .. Natural (Comp_Vecs.Length (A_Comps)) loop
                        if Comp_Vecs.Element (A_Comps, ACI).Is_Disc then
                           Comp_Vecs.Append (A_Discs, Comp_Vecs.Element (A_Comps, ACI));
                        end if;
                     end loop;
                     for I in 1 .. List_Length (SC_Assocs) loop
                        declare
                           A_N    : constant Node_Id  := List_Item (SC_Assocs, I);
                           A_R    : constant Node_Rec := Get_Node (A_N);
                           Expr_N : Node_Id           := A_N;
                           procedure Check_Anc_Sub_Disc (AD : Comp_Entry) is
                              DTI     : constant Type_Info := Get_Type_Info (Ctx, AD.Comp_Type);
                              EV      : constant Expr_Val  := Emit_Expr (Ctx, Expr_N, AD.Comp_Type);
                              Sub_R_U : Unbounded_String;
                              AF      : Boolean;
                              AFE     : Field_Entry;
                           begin
                              if Length (EV.Reg) > 0 then
                                 Sub_R_U := To_Unbounded_String
                                   (Emit_Typed_Scalar_Convert
                                      (Ctx, To_String (EV.Reg), EV.Ada_Type, To_String (EV.Pir_Type),
                                       AD.Comp_Type, To_String (DTI.Pir_Type), Check_Range => Ctx.Enable_Checks));
                              end if;
                              if Length (Sub_R_U) = 0 or else not Node_Valid (AD.Def_Node) then
                                 return;
                              end if;
                              if Var_Maps.Contains (Ctx.Vars, AD.Def_Node) then
                                 declare
                                    Act_R : constant String := To_String (Var_Maps.Element (Ctx.Vars, AD.Def_Node).Pir_Name);
                                    Neq   : constant String := Next_Reg (Ctx.E, "esne");
                                 begin
                                    Emit_Inst (Ctx.E, Neq & " = cmp_ne." & To_String (DTI.Pir_Type) & " " & Act_R & ", " & To_String (Sub_R_U));
                                    Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                 end;
                              else
                                 Lookup_Field (Ctx, Anc_Full, AD.Def_Node, AF, AFE);
                                 if AF then
                                    declare
                                       FP    : constant String := Emit_Field_Addr (Ctx, Tmp_Ptr, AFE.Byte_Offset);
                                       Act_R : constant String := Emit_Load_Scalar_Field (Ctx, FP, AFE, DTI, AD.Comp_Type);
                                       Neq   : constant String := Next_Reg (Ctx.E, "esne");
                                    begin
                                       Emit_Inst (Ctx.E, Neq & " = cmp_ne." & To_String (DTI.Pir_Type) & " " & Act_R & ", " & To_String (Sub_R_U));
                                       Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                    end;
                                 end if;
                              end if;
                           end Check_Anc_Sub_Disc;
                        begin
                           if A_R.Elem_Kind = An_Association then
                              Expr_N := A_R.C2;
                           end if;
                           if A_R.Elem_Kind = An_Association and then List_Length (A_R.L1) > 0 then
                              for S in 1 .. List_Length (A_R.L1) loop
                                 declare
                                    Want : constant String := To_Lower (Name_Text (Get_Node (List_Item (A_R.L1, S)).Name));
                                 begin
                                    for ADI in 1 .. Natural (Comp_Vecs.Length (A_Discs)) loop
                                       declare
                                          AD : constant Comp_Entry := Comp_Vecs.Element (A_Discs, ADI);
                                       begin
                                          if Node_Valid (AD.Def_Node)
                                            and then To_Lower (Name_Text (Get_Node (AD.Def_Node).Name)) = Want
                                          then
                                             Check_Anc_Sub_Disc (AD);
                                             exit;
                                          end if;
                                       end;
                                    end loop;
                                 end;
                              end loop;
                           else
                              Pos_K := Pos_K + 1;
                              if Pos_K <= Natural (Comp_Vecs.Length (A_Discs)) then
                                 Check_Anc_Sub_Disc (Comp_Vecs.Element (A_Discs, Pos_K));
                              end if;
                           end if;
                        end;
                     end loop;
                  end;
               end if;

               -- Default-init ancestor components AFTER discriminants are stored and bound in Ctx.Vars!
               Emit_Default_Init_Impl
                 (Ctx            => Ctx,
                  Dst_Ptr        => Tmp_Ptr,
                  Dst_Type       => Anc_Type,
                  Activate_Tasks => False,
                  Skip_Fin_Reg   => False,
                  Skip_Discs     => True);
               -- Re-store derived tag in case Anc_Type default-init wrote Anc_Type's tag at offset 0!
               Emit_Store_Tag (Ctx, Tmp_Ptr, Rec_T);
            end if;

            for AI in 1 .. Natural (Node_Vecs.Length (Added)) loop
               Var_Maps.Exclude (Ctx.Vars, Node_Vecs.Element (Added, AI));
            end loop;
         end;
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
     (Ctx         : Context;
      Node        : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      Rec              : constant Node_Rec := Get_Node (Node);
      Acc_T            : Node_Id           := Rec.Sem_Type;
      Des_T            : Node_Id           := Nil_Node_Id;
      Des_TI           : Type_Info;
      Des_Is_Uncon_Arr : Boolean           := False;
      Des_Sub          : Node_Id           := Nil_Node_Id;
      Res              : Expr_Val;

      function Access_Designated_Subtype_Ind (AType : Node_Id) return Node_Id is
         Cur : Node_Id := AType;
      begin
         -- Check inline subtype indication on access subtype (e.g. `subtype S is Acc (1 .. 5)`)
         for Step in 1 .. 8 loop
            exit when not Node_Valid (Cur);
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication
                 and then Node_Valid (CR.C2)
               then
                  return Cur;
               elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (CR.C1)
                 and then Get_Node (CR.C1).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (CR.C1).C2)
               then
                  return CR.C1;
               elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (CR.C1)
               then
                  declare
                     C1 : Node_Id := CR.C1;
                  begin
                     if Get_Node (C1).Def_Kind = A_Subtype_Indication and then Node_Valid (Get_Node (C1).C1) then
                        C1 := Get_Node (C1).C1;
                     end if;
                     declare
                        Nxt : Node_Id := Nil_Node_Id;
                     begin
                        if Node_Valid (Get_Node (C1).Sem_Type) then
                           Nxt := Get_Node (C1).Sem_Type;
                        elsif Node_Valid (Get_Node (C1).Sem_Def) then
                           Nxt := Decl_Of_Def_Name (Get_Node (C1).Sem_Def);
                        end if;
                        exit when not Node_Valid (Nxt) or else Nxt = Cur;
                        Cur := Nxt;
                     end;
                  end;
               else
                  exit;
               end if;
            end;
         end loop;

         -- Check designated subtype indication in `type A is access Subtype_Mark Constraint;`
         declare
            FD : Node_Id := Nil_Node_Id;
         begin
            if Node_Valid (AType) then
               FD := Full_Type_Decl (Base_Type_Decl (AType));
            end if;
            if Node_Valid (FD) and then Node_Valid (Get_Node (FD).C2) then
               declare
                  TD : constant Node_Id := Get_Node (FD).C2;
               begin
                  if Get_Node (TD).Elem_Kind = A_Definition
                    and then Get_Node (TD).Def_Kind = A_Type_Definition
                    and then Get_Node (TD).Type_Kind = An_Access_Type_Definition
                    and then Node_Valid (Get_Node (TD).C1)
                    and then Get_Node (Get_Node (TD).C1).Elem_Kind = A_Definition
                    and then Get_Node (Get_Node (TD).C1).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Get_Node (TD).C1).C2)
                  then
                     return Get_Node (TD).C1;
                  end if;
               end;
            end if;
         end;
         return Nil_Node_Id;
      end Access_Designated_Subtype_Ind;

      -- RM 9.3(2)-(3): Temporarily bind Ctx.Cur_Master_Reg to the master of
      -- the access type Acc_T (NOT the enclosing subprogram/block executing `new`).
      procedure Enter_Acc_Master (Saved : out Unbounded_String) is
         Acc_Decl : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (Acc_T) then
            Acc_Decl := Full_Type_Decl (Base_Type_Decl (Acc_T));
         end if;
         Saved := Ctx.Cur_Master_Reg;
         if Node_Valid (Acc_Decl) and then Var_Maps.Contains (Ctx.Vars, Acc_Decl)
           and then (Var_Maps.Element (Ctx.Vars, Acc_Decl).Kind = VK_Global_Ptr
                     or else (Var_Maps.Element (Ctx.Vars, Acc_Decl).Kind = VK_Local_Alloca
                              and then Length (Var_Maps.Element (Ctx.Vars, Acc_Decl).Desc_Global) > 0))
         then
            declare
               VI : constant Var_Info := Var_Maps.Element (Ctx.Vars, Acc_Decl);
               MV : constant String := Next_Reg (Ctx.E, "amv");
            begin
               if VI.Kind = VK_Local_Alloca and then VI.Owner_Subp = Ctx.Cur_Subp_Node then
                  Emit_Inst (Ctx.E, MV & " = load.ptr " & To_String (VI.Pir_Name) & ", align 8");
                  Ctx.Cur_Master_Reg := To_Unbounded_String (MV);
               else
                  declare
                     MSym : constant String :=
                       A95_Containers.Sel_Str
                         (Length (VI.Desc_Global) > 0,
                          To_String (VI.Desc_Global),
                          To_String (VI.Pir_Name));
                     MA   : constant String := Next_Reg (Ctx.E, "ama");
                  begin
                     if MSym'Length > 0 then
                        Emit_Inst (Ctx.E, MA & " = addr " & MSym);
                        Emit_Inst (Ctx.E, MV & " = load.ptr " & MA & ", align 8");
                        Ctx.Cur_Master_Reg := To_Unbounded_String (MV);
                     end if;
                  end;
               end if;
            end;
         elsif Node_Valid (Acc_Decl) and then Is_Access_To_Object (Acc_Decl) then
            -- Library-level access type: tasks depend on the environment master
            Ctx.Cur_Master_Reg := Null_Unbounded_String;
         end if;
      end Enter_Acc_Master;

      procedure Emit_Pool_Or_Heap_Alloc
        (Size_I64  : String;
         Align_I64 : String;
         Out_Ptr   : out Unbounded_String)
      is
         Pool_Expr : constant Node_Id := Find_Storage_Pool_Expr (Acc_T);

         -- RM 13.11(18): Check for `for Acc'Storage_Size use Expr;` on Acc_T or
         -- its subtype/derived-type ancestors, and enforce the collection byte budget.
         procedure Emit_Storage_Size_Budget_Check is
            Cur     : Node_Id := Acc_T;
            SS_Expr : Node_Id := Nil_Node_Id;
            SS_Base : Node_Id := Nil_Node_Id;
         begin
            if Ctx.Sem = null or else not Node_Valid (Acc_T) then
               return;
            end if;
            for Step in 1 .. 16 loop
               exit when not Node_Valid (Cur);
               if Has_Sem (Cur) and then Get_Sem (Ctx.Sem, Cur).Has_Storage_Sz
                 and then Node_Valid (Get_Sem (Ctx.Sem, Cur).Storage_Sz_Expr)
               then
                  SS_Expr := Get_Sem (Ctx.Sem, Cur).Storage_Sz_Expr;
                  SS_Base := Full_Type_Decl (Base_Type_Decl (Cur));
                  exit;
               end if;
               declare
                  FT : constant Node_Id := Full_Type_Decl (Cur);
               begin
                  if Node_Valid (FT) and then FT /= Cur and then Has_Sem (FT)
                    and then Get_Sem (Ctx.Sem, FT).Has_Storage_Sz
                    and then Node_Valid (Get_Sem (Ctx.Sem, FT).Storage_Sz_Expr)
                  then
                     SS_Expr := Get_Sem (Ctx.Sem, FT).Storage_Sz_Expr;
                     SS_Base := FT;
                     exit;
                  end if;
                  declare
                     C_Node : Node_Id := Cur;
                     CR     : Node_Rec;
                     Next_N : Node_Id := Nil_Node_Id;
                  begin
                     if Node_Valid (FT) then
                        C_Node := FT;
                     end if;
                     CR := Get_Node (C_Node);
                     if CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                       and then Node_Valid (CR.C2)
                       and then Get_Node (CR.C2).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (CR.C2).C1)
                     then
                        Next_N := Get_Node (Get_Node (CR.C2).C1).Sem_Type;
                        if not Node_Valid (Next_N) and then Node_Valid (Get_Node (Get_Node (CR.C2).C1).Sem_Def) then
                           Next_N := Decl_Of_Def_Name (Get_Node (Get_Node (CR.C2).C1).Sem_Def);
                        end if;
                     elsif CR.Elem_Kind = A_Declaration and then Node_Valid (CR.C2)
                       and then Get_Node (CR.C2).Def_Kind = A_Type_Definition
                       and then Get_Node (CR.C2).Type_Kind = A_Derived_Type_Definition
                       and then Node_Valid (Get_Node (CR.C2).C1)
                     then
                        declare
                           Sub : Node_Id := Get_Node (CR.C2).C1;
                        begin
                           if Get_Node (Sub).Def_Kind = A_Subtype_Indication and then Node_Valid (Get_Node (Sub).C1) then
                              Sub := Get_Node (Sub).C1;
                           end if;
                           Next_N := Get_Node (Sub).Sem_Type;
                           if not Node_Valid (Next_N) and then Node_Valid (Get_Node (Sub).Sem_Def) then
                              Next_N := Decl_Of_Def_Name (Get_Node (Sub).Sem_Def);
                           end if;
                        end;
                     end if;
                     exit when not Node_Valid (Next_N) or else Next_N = Cur or else Next_N = C_Node;
                     Cur := Next_N;
                  end;
               end;
            end loop;

            if not Node_Valid (SS_Expr) then
               return;
            end if;

            declare
               SSI      : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, SS_Expr);
               Lim_R    : Unbounded_String;
               SS_Tag_N : Node_Id := SS_Expr;
            begin
               if Node_Valid (SS_Base) then
                  SS_Tag_N := SS_Base;
               end if;
               declare
                  Used_Sym : constant String :=
                    "@__ada_ssz_used_" & Img (Natural (SS_Tag_N));
                  UA       : constant String := Next_Reg (Ctx.E, "ssua");
                  UV       : constant String := Next_Reg (Ctx.E, "ssuv");
                  NV       : constant String := Next_Reg (Ctx.E, "ssnv");
                  C_Zero   : constant String := Next_Reg (Ctx.E, "ssz0");
                  C_Over   : constant String := Next_Reg (Ctx.E, "ssov");
                  C_Wrap   : constant String := Next_Reg (Ctx.E, "sswr");
                  C_Bad1   : constant String := Next_Reg (Ctx.E, "ssb1");
                  C_Bad    : constant String := Next_Reg (Ctx.E, "ssbd");
               begin
               if SSI.Has_Static_Val and then SSI.Static_Val.Kind = A95_Univ.SV_Int
                 and then A95_Univ.Fits_I64 (SSI.Static_Val.Int_Val)
               then
                  Lim_R := To_Unbounded_String
                    (Emit_Int_Const (Ctx, A95_Univ.To_I64 (SSI.Static_Val.Int_Val), "i64", "sslim"));
               else
                  declare
                     Tag    : constant String := Img (Natural (SS_Expr));
                     Flg_S  : constant String := "@__ada_ssz_f_" & Tag;
                     Val_S  : constant String := "@__ada_ssz_v_" & Tag;
                     FA     : constant String := Next_Reg (Ctx.E, "ssfa");
                     FV     : constant String := Next_Reg (Ctx.E, "ssfv");
                     VA     : constant String := Next_Reg (Ctx.E, "ssva");
                     L_Eval : constant String := Next_Label (Ctx.E, "ss_ev");
                     L_Done : constant String := Next_Label (Ctx.E, "ss_dn");
                     V64    : constant String := Next_Reg (Ctx.E, "ssv");
                  begin
                     Add_Global_Decl (Ctx.E, Flg_S, Flg_S & " = global i8 = 0, align 1");
                     Add_Global_Decl (Ctx.E, Val_S, Val_S & " = global i64 = 0, align 8");
                     Emit_Inst (Ctx.E, FA & " = addr " & Flg_S);
                     Emit_Inst (Ctx.E, FV & " = load.i8 " & FA & ", align 1");
                     Emit_Term (Ctx.E, "br " & FV & ", " & L_Done & ", " & L_Eval);
                     Emit_Label (Ctx.E, L_Eval);
                     declare
                        SV  : constant Expr_Val := Emit_Expr (Ctx, SS_Expr);
                        W64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (SV.Reg), To_String (SV.Pir_Type), False);
                        VA2 : constant String := Next_Reg (Ctx.E, "ssva2");
                        FA2 : constant String := Next_Reg (Ctx.E, "ssfa2");
                     begin
                        Emit_Inst (Ctx.E, VA2 & " = addr " & Val_S);
                        Emit_Inst (Ctx.E, "store.i64 " & W64 & ", " & VA2 & ", align 8");
                        Emit_Inst (Ctx.E, FA2 & " = addr " & Flg_S);
                        Emit_Inst (Ctx.E, "store.i8 1, " & FA2 & ", align 1");
                     end;
                     Emit_Term (Ctx.E, "jmp " & L_Done);
                     Emit_Label (Ctx.E, L_Done);
                     Emit_Inst (Ctx.E, VA & " = addr " & Val_S);
                     Emit_Inst (Ctx.E, V64 & " = load.i64 " & VA & ", align 8");
                     Lim_R := To_Unbounded_String (V64);
                  end;
               end if;
               Add_Global_Decl (Ctx.E, Used_Sym, Used_Sym & " = global i64 = 0, align 8");
               Emit_Inst (Ctx.E, UA & " = addr " & Used_Sym);
               Emit_Inst (Ctx.E, UV & " = load.i64 " & UA & ", align 8");
               Emit_Inst (Ctx.E, NV & " = add.i64 " & UV & ", " & Size_I64);
               Emit_Inst (Ctx.E, C_Zero & " = cmp_le_s.i64 " & To_String (Lim_R) & ", 0");
               Emit_Inst (Ctx.E, C_Over & " = cmp_gt_s.i64 " & NV & ", " & To_String (Lim_R));
               Emit_Inst (Ctx.E, C_Wrap & " = cmp_lt_s.i64 " & NV & ", " & UV);
               Emit_Inst (Ctx.E, C_Bad1 & " = or.i8 " & C_Zero & ", " & C_Over);
               Emit_Inst (Ctx.E, C_Bad & " = or.i8 " & C_Bad1 & ", " & C_Wrap);
               Emit_Check_Fail_If (Ctx, C_Bad, Storage_Error_Tag (Ctx));
               Emit_Inst (Ctx.E, "store.i64 " & NV & ", " & UA & ", align 8");
               end;
            end;
         end Emit_Storage_Size_Budget_Check;
      begin
         if Node_Valid (Pool_Expr) then
            declare
               Pool_V   : constant Expr_Val := Emit_LValue (Ctx, Pool_Expr);
               Alloc_FN : Node_Id           := Nil_Node_Id;
            begin
               if Node_Valid (Pool_V.Ada_Type) then
                  Alloc_FN := Find_Pool_Subp (Ctx, Pool_V.Ada_Type, "allocate");
               end if;
               if Node_Valid (Alloc_FN) and then Length (Pool_V.Reg) > 0 then
                  declare
                     SInfo     : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Alloc_FN);
                     Addr_Slot : constant String    := Next_Reg (Ctx.E, "spa");
                     Addr_I64  : constant String    := Next_Reg (Ctx.E, "spi");
                     Addr_Ptr  : constant String    := Next_Reg (Ctx.E, "spp");
                     SL_Pfx    : Unbounded_String   := Null_Unbounded_String;
                  begin
                     Ensure_Extern_Subp (Ctx, SInfo);
                     Emit_Entry_Alloca (Ctx.E, Addr_Slot & " = alloca i64, align 8");
                     Emit_Inst (Ctx.E, "store.i64 0, " & Addr_Slot & ", align 8");
                     if SInfo.Needs_SL and then not SInfo.Is_C_Import then
                        if SInfo.Parent_Subp = Ctx.Cur_Subp_Node and then Length (Ctx.Cur_Frame_Reg) > 0 then
                           SL_Pfx := Ctx.Cur_Frame_Reg & To_Unbounded_String (", ");
                        elsif Length (Ctx.Cur_SL_Reg) > 0 then
                           SL_Pfx := Ctx.Cur_SL_Reg & To_Unbounded_String (", ");
                        else
                           SL_Pfx := To_Unbounded_String ("null, ");
                        end if;
                     end if;
                     Emit_Call_Or_Invoke
                       (Ctx, To_String (SInfo.Pir_Name),
                        To_String (SL_Pfx) & To_String (Pool_V.Reg) & ", " & Addr_Slot & ", " & Size_I64 & ", " & Align_I64);
                     Emit_Inst (Ctx.E, Addr_I64 & " = load.i64 " & Addr_Slot & ", align 8");
                     Emit_Inst (Ctx.E, Addr_Ptr & " = inttoptr.ptr " & Addr_I64);
                     Out_Ptr := To_Unbounded_String (Addr_Ptr);
                     return;
                  end;
               end if;
            end;
         end if;
         Emit_Storage_Size_Budget_Check;
         Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Size_I64 & ", " & Align_I64, "ptr", Out_Ptr);
      end Emit_Pool_Or_Heap_Alloc;

      procedure Emit_Task_Action_On_Obj
        (Obj_Ptr  : String;
         Obj_Type : Node_Id;
         Fn_Name  : String;
         Depth    : Natural := 0;
         Err_Slot : String  := "")
      is
         TI : Type_Info;
      begin
         if not Node_Valid (Obj_Type) or else Depth > 16 then
            return;
         end if;
         TI := Get_Type_Info (Ctx, Obj_Type);
         if TI.Kind = TK_Task or else Is_Task_Type (Obj_Type) then
            declare
               TH : constant String := Next_Reg (Ctx.E, "ath");
            begin
               Add_Extern_Func (Ctx.E, Fn_Name, "extern func " & Fn_Name & "(%t: ptr) -> void cc ""c""");
               Emit_Inst (Ctx.E, TH & " = load.ptr " & Obj_Ptr & ", align 8");
               -- RM 9.2(5) / 9.3(5): When activating multiple tasks created by an allocator,
               -- failure of one task's activation must NOT prevent activating the remaining tasks;
               -- capture the exception occurrence in Err_Slot and continue!
               if Fn_Name = "@__ada_task_activate" and then Err_Slot'Length > 0 then
                  declare
                     Unw_L  : constant String := Next_Label (Ctx.E, "tau");
                     Cont_L : constant String := Next_Label (Ctx.E, "tac");
                     Sav_L  : constant String := Next_Label (Ctx.E, "tas");
                     Exn_R  : constant String := Next_Reg (Ctx.E, "tae");
                     Cur_E  : constant String := Next_Reg (Ctx.E, "tace");
                     Is_Nil : constant String := Next_Reg (Ctx.E, "tanil");
                  begin
                     Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
                         Current_Exn   => Null_Unbounded_String,
                         In_Handler    => False,
                         Cleanup_Depth => Cleanup_Depth (Ctx)));
                     Emit_Call_Or_Invoke (Ctx, Fn_Name, TH, Nounwind => False);
                     Handler_Vecs.Delete_Last (Ctx.Handlers);
                     if not Is_Terminated (Ctx.E) then
                        Emit_Term (Ctx.E, "jmp " & Cont_L);
                     end if;
                     Emit_Label (Ctx.E, Unw_L, Exn_R & ": ptr");
                     Emit_Inst (Ctx.E, Cur_E & " = load.ptr " & Err_Slot & ", align 8");
                     Emit_Inst (Ctx.E, Is_Nil & " = cmp_eq.ptr " & Cur_E & ", null");
                     Emit_Term (Ctx.E, "br " & Is_Nil & ", " & Sav_L & ", " & Cont_L);
                     Emit_Label (Ctx.E, Sav_L);
                     Emit_Inst (Ctx.E, "store.ptr " & Exn_R & ", " & Err_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Cont_L);
                     Emit_Label (Ctx.E, Cont_L);
                  end;
               else
                  Emit_Call_Or_Invoke (Ctx, Fn_Name, TH, Nounwind => (Fn_Name = "@__ada_task_abort"));
               end if;
            end;
            return;
         end if;

         if TI.Kind = TK_Constrained_Array or else TI.Kind = TK_Unconstrained_Array then
            declare
               Elem_T  : constant Node_Id   := Array_Component_Type (Obj_Type);
               Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
               ND      : constant Positive  := Positive'Max (1, TI.NDims);
            begin
               if not Type_Has_Tasks (Ctx, Elem_T) then
                  return;
               end if;
               declare
                  Data_Ptr : Unbounded_String := To_Unbounded_String (Obj_Ptr);
                  Firsts   : Str_Array;
                  Lasts    : Str_Array;
                  Tot_E    : Unbounded_String;
                  Tot_B    : Unbounded_String;
                  IV_Slot  : constant String := Next_Reg (Ctx.E, "taiv");
                  Hdr_L    : constant String := Next_Label (Ctx.E, "tact_h");
                  Bdy_L    : constant String := Next_Label (Ctx.E, "tact_b");
                  End_L    : constant String := Next_Label (Ctx.E, "tact_e");
                  Cur_I    : constant String := Next_Reg (Ctx.E, "tai");
                  Cond     : constant String := Next_Reg (Ctx.E, "tac");
                  Nxt_I    : constant String := Next_Reg (Ctx.E, "tani");
               begin
                  if TI.Kind = TK_Unconstrained_Array or else TI.Is_Dynamic then
                     declare
                        Arr_V : Expr_Val;
                     begin
                        A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Obj_Ptr, Obj_Type, Arr_V);
                        Data_Ptr := Arr_V.Reg;
                        for D in 1 .. ND loop
                           Firsts (D) := Arr_V.First_Regs (D);
                           Lasts (D)  := Arr_V.Last_Regs (D);
                        end loop;
                     end;
                  else
                     declare
                        Dummy_A : Expr_Val;
                     begin
                        Dummy_A.Ada_Type := Obj_Type;
                        Dummy_A.NDims    := ND;
                        for D in 1 .. ND loop
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy_A, D, Firsts (D), Lasts (D));
                        end loop;
                     end;
                  end if;
                  A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);
                  Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                  Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Emit_Label (Ctx.E, Hdr_L);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                  Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                  Emit_Label (Ctx.E, Bdy_L);
                  Emit_Task_Action_On_Obj (Emit_Elem_Ptr (Ctx, Elem_TI, To_String (Data_Ptr), Cur_I), Elem_T, Fn_Name, Depth + 1, Err_Slot);
                  Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Emit_Label (Ctx.E, End_L);
               end;
            end;
            return;
         end if;

         if TI.Kind = TK_Record or else Is_Record (Obj_Type) then
            declare
               Comps : Comp_Vecs.Vector;
            begin
               Collect_Record_Components (Ctx, Obj_Type, Comps);
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if not C.Is_Disc and then Type_Has_Tasks (Ctx, C.Comp_Type) then
                        declare
                           Found : Boolean;
                           FE    : Field_Entry;
                        begin
                           Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                           if Found then
                              Emit_Task_Action_On_Obj (Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type, Fn_Name, Depth + 1, Err_Slot);
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end;
         end if;
      end Emit_Task_Action_On_Obj;

      procedure Emit_Task_Action_On_Array
        (Base_Ptr  : String;
         Tot_Elems : String;
         Elem_T    : Node_Id;
         Elem_TI   : Type_Info;
         Fn_Name   : String;
         Err_Slot  : String := "")
      is
         IV_Slot : constant String := Next_Reg (Ctx.E, "taav");
         Hdr_L   : constant String := Next_Label (Ctx.E, "taar_h");
         Bdy_L   : constant String := Next_Label (Ctx.E, "taar_b");
         End_L   : constant String := Next_Label (Ctx.E, "taar_e");
         Cur_I   : constant String := Next_Reg (Ctx.E, "taai");
         Cond    : constant String := Next_Reg (Ctx.E, "taac");
         Nxt_I   : constant String := Next_Reg (Ctx.E, "taan");
      begin
         if not Type_Has_Tasks (Ctx, Elem_T) then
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
         Emit_Task_Action_On_Obj (Emit_Elem_Ptr (Ctx, Elem_TI, Base_Ptr, Cur_I), Elem_T, Fn_Name, Err_Slot => Err_Slot);
         Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
         Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & Hdr_L);
         Emit_Label (Ctx.E, End_L);
      end Emit_Task_Action_On_Array;

      procedure Emit_Reraise_If_Act_Err (Err_Slot : String) is
         Err_V   : constant String := Next_Reg (Ctx.E, "taev");
         Has_Err : constant String := Next_Reg (Ctx.E, "tahe");
         Rer_L   : constant String := Next_Label (Ctx.E, "tarer");
         Ok_L    : constant String := Next_Label (Ctx.E, "taok");
      begin
         Emit_Inst (Ctx.E, Err_V & " = load.ptr " & Err_Slot & ", align 8");
         Emit_Inst (Ctx.E, Has_Err & " = cmp_ne.ptr " & Err_V & ", null");
         Emit_Term (Ctx.E, "br " & Has_Err & ", " & Rer_L & ", " & Ok_L);
         Emit_Label (Ctx.E, Rer_L);
         Emit_Raise_Occurrence (Ctx, Err_V);
         Emit_Label (Ctx.E, Ok_L);
      end Emit_Reraise_If_Act_Err;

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
      if Node_Valid (Target_Type) then
         Acc_T := Target_Type;
      end if;
      if Node_Valid (Acc_T) and then Is_Access (Acc_T) then
         Des_T := Designated_Type (Acc_T);
      end if;
      if Node_Valid (Des_T) then
         Des_TI := Get_Type_Info (Ctx, Des_T);
         Des_Is_Uncon_Arr :=
           Des_TI.Kind = TK_Unconstrained_Array
           or else (Is_Unconstrained (Des_T) and then Is_Array (Des_T))
           or else (Des_TI.Kind = TK_Constrained_Array and then Des_TI.Is_Dynamic);
      end if;
      Des_Sub := Access_Designated_Subtype_Ind (Acc_T);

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
               Init_Val : Expr_Val;
            begin
               if QR.Elem_Kind = An_Expression and then QR.Expr_Kind = A_Qualified_Expression then
                  Init_Val := Emit_Expr (Ctx, Qual, Alloc_T);
               else
                  Init_Val := Emit_Expr (Ctx, QR.C2, Alloc_T);
               end if;
               if Des_Is_Uncon_Arr
                 or else Alloc_TI.Kind = TK_Unconstrained_Array
                 or else (Alloc_TI.Kind = TK_Constrained_Array and then Alloc_TI.Is_Dynamic)
               then
                  -- Heap-allocate array data + pack @__ada_arr_desc
                  declare
                     ND       : Positive           := 1;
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
                     if Init_Val.NDims > 0 then
                        ND := Init_Val.NDims;
                     elsif Alloc_TI.NDims > 0 then
                        ND := Alloc_TI.NDims;
                     end if;
                     for D in 1 .. ND loop
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Init_Val, D, Firsts (D), Lasts (D));
                     end loop;
                     -- RM 4.8(10) Ada 95 sliding: if the access type's designated subtype is a
                     -- constrained array subtype (e.g. `type A_CA is access UA (3 .. 4)`), check
                     -- matching lengths and slide descriptor bounds to the target index constraint!
                     declare
                        Pack_Firsts : Str_Array := Firsts;
                        Pack_Lasts  : Str_Array := Lasts;
                     begin
                        if Node_Valid (Des_Sub)
                          and then Get_Node (Des_Sub).Def_Kind = A_Subtype_Indication
                          and then Node_Valid (Get_Node (Des_Sub).C2)
                          and then Get_Node (Get_Node (Des_Sub).C2).Constraint_Kind = An_Index_Constraint
                        then
                           declare
                              IC      : constant Node_Id := Get_Node (Des_Sub).C2;
                              Tgt_Arr : Expr_Val;
                           begin
                              if List_Length (Get_Node (IC).L1) = ND then
                                 Tgt_Arr.Kind     := EK_Slice;
                                 Tgt_Arr.Ada_Type := Des_T;
                                 Tgt_Arr.NDims    := ND;
                                 for D in 1 .. ND loop
                                    declare
                                       Rng_N  : constant Node_Id := List_Item (Get_Node (IC).L1, D);
                                       RPir, RLo, RHi : Unbounded_String;
                                       Idx_T  : constant Node_Id := Array_Index_Type (Des_T, D);
                                       Idx_U  : constant Boolean :=
                                         Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                                         and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep;
                                    begin
                                       if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Rng_N) and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Hi, Rng_N) then
                                          Pack_Firsts (D) := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, Rng_N);
                                          Pack_Lasts (D)  := Node_Str_Maps.Element (Ctx.Dyn_Sub_Hi, Rng_N);
                                       else
                                          Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                                          if Length (RLo) > 0 and then Length (RHi) > 0 then
                                             Pack_Firsts (D) := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RLo), To_String (RPir), Idx_U));
                                             Pack_Lasts (D)  := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RHi), To_String (RPir), Idx_U));
                                          end if;
                                       end if;
                                       Tgt_Arr.First_Regs (D) := Pack_Firsts (D);
                                       Tgt_Arr.Last_Regs (D)  := Pack_Lasts (D);
                                    end;
                                 end loop;
                                 if Ctx.Enable_Checks then
                                    A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Tgt_Arr, Init_Val, ND);
                                 end if;
                              end if;
                           end;
                        end if;
                        A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Pack_Firsts, Pack_Lasts, ND, Elem_Sz, Tot_E, Tot_B);
                        Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                        Emit_Pool_Or_Heap_Alloc (Alloc_Sz, Img (Elem_Al), Data_Ptr);
                        if Type_Has_Controlled_Parts (Ctx, Elem_T) then
                           Emit_Copy_Composite_Impl
                             (Ctx, To_String (Data_Ptr), Init_Val, Alloc_T,
                              Is_Assign    => False,
                              Register_Fin => False,
                              Skip_Adjust  => Is_Pure_Aggregate_Expr (Ctx, QR.C2));
                        else
                           Emit_Guarded_Memmove (Ctx, To_String (Data_Ptr), To_String (Init_Val.Reg), To_String (Tot_B), Elem_Al);
                        end if;
                        Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Img (Arr_Desc_Size) & ", 8", "ptr", Desc_Ptr);
                        A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, To_String (Desc_Ptr), To_String (Data_Ptr), Pack_Firsts, Pack_Lasts, ND);
                     end;
                     if Type_Has_Controlled_Parts (Ctx, Elem_T) then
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
                     Emit_Pool_Or_Heap_Alloc (Alloc_Sz, "8", Heap_Ptr);
                     Emit_Copy_Composite_Impl
                       (Ctx, To_String (Heap_Ptr), Init_Val, Alloc_T,
                        Is_Assign    => False,
                        Register_Fin => False,
                        Skip_Adjust  => Is_Pure_Aggregate_Expr (Ctx, QR.C2));
                     Register_Heap_Finalizer (Ctx, Acc_T, To_String (Heap_Ptr), Alloc_T);
                     Res.Reg := Heap_Ptr;
                     return Res;
                  end;

               else
                  declare
                     Sz       : Positive          := 1;
                     Al       : constant Positive := Safe_Align (Alloc_TI.Align);
                     Heap_Ptr : Unbounded_String;
                  begin
                     if Alloc_TI.Byte_Size > 0 then
                        Sz := Alloc_TI.Byte_Size;
                     end if;
                     if Alloc_TI.Kind = TK_Scalar then
                        declare
                           Chk_Dst : Node_Id := Alloc_T;
                        begin
                           if Node_Valid (Des_Sub) then
                              Chk_Dst := Des_Sub;
                           elsif Node_Valid (Des_T) then
                              Chk_Dst := Des_T;
                           end if;
                           declare
                              Conv_R    : constant String :=
                                Emit_Typed_Scalar_Convert
                                  (Ctx         => Ctx,
                                   Val_Reg     => To_String (Init_Val.Reg),
                                   Src_Type    => Init_Val.Ada_Type,
                                   Src_Pir     => To_String (Init_Val.Pir_Type),
                                   Dst_Type    => Chk_Dst,
                                   Dst_Pir     => To_String (Alloc_TI.Pir_Type),
                                   Check_Range => Ctx.Enable_Checks);
                              Store_Pir : constant String := Elem_Storage_Pir_Type (Ctx, Alloc_TI);
                              Final_R   : Unbounded_String := To_Unbounded_String (Conv_R);
                           begin
                              Emit_Pool_Or_Heap_Alloc (Img (Sz), Img (Al), Heap_Ptr);
                              if Store_Pir /= To_String (Alloc_TI.Pir_Type) then
                                 Final_R := To_Unbounded_String
                                   (Emit_Int_Convert (Ctx, Conv_R, To_String (Alloc_TI.Pir_Type), Store_Pir, Alloc_TI.Is_Unsigned));
                              end if;
                              Emit_Inst (Ctx.E, "store." & Store_Pir & " " & To_String (Final_R) & ", " & To_String (Heap_Ptr) & ", align " & Img (Al));
                           end;
                        end;
                     else
                        Emit_Pool_Or_Heap_Alloc (Img (Sz), Img (Al), Heap_Ptr);
                        Emit_Copy_Composite_Impl
                          (Ctx, To_String (Heap_Ptr), Init_Val, Alloc_T,
                           Is_Assign    => False,
                           Register_Fin => False,
                           Skip_Adjust  => Is_Pure_Aggregate_Expr (Ctx, QR.C2));
                        if Alloc_TI.Is_Tagged or else Is_Tagged (Alloc_T) then
                           Emit_Store_Tag (Ctx, To_String (Heap_Ptr), Alloc_T);
                        end if;
                        if Type_Has_Controlled_Parts (Ctx, Alloc_T) then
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
                 or else (Alloc_TI.Kind = TK_Constrained_Array and then Alloc_TI.Is_Dynamic)
                 or else (Node_Valid (Constr) and then Get_Node (Constr).Constraint_Kind = An_Index_Constraint)
               then
                  declare
                     Has_IC  : constant Boolean :=
                       Node_Valid (Constr) and then Get_Node (Constr).Constraint_Kind = An_Index_Constraint;
                     ND      : Positive           := 1;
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
                     if Has_IC then
                        ND := List_Length (Get_Node (Constr).L1);
                     elsif Alloc_TI.NDims > 0 then
                        ND := Alloc_TI.NDims;
                     end if;
                     for D in 1 .. ND loop
                        if Has_IC then
                           declare
                              Rng : constant Node_Id := List_Item (Get_Node (Constr).L1, D);
                              Pir_T, Lo_R, Hi_R : Unbounded_String;
                              Idx_T : constant Node_Id := Array_Index_Type (Alloc_T, D);
                              Is_U  : constant Boolean :=
                                Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned;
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
                     Emit_Pool_Or_Heap_Alloc (Alloc_Sz, Img (Elem_Al), Data_Ptr);
                     Emit_Guarded_Memset_Zero (Ctx, To_String (Data_Ptr), To_String (Tot_B), Elem_Al);
                     declare
                        Saved_M   : Unbounded_String;
                        Has_Tasks : constant Boolean := Type_Has_Tasks (Ctx, Alloc_T);
                     begin
                        Enter_Acc_Master (Saved_M);
                        -- RM 9.2(4)-(5): Create all array-element tasks first, then activate ONLY
                        -- those newly-created tasks (and abort them on exception during init)!
                        if Has_Tasks then
                           declare
                              Unw_L : constant String := Next_Label (Ctx.E, "talu");
                              Dn_L  : constant String := Next_Label (Ctx.E, "tald");
                              Exn_R : constant String := Next_Reg (Ctx.E, "tale");
                           begin
                              Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
                                  Current_Exn   => Null_Unbounded_String,
                                  In_Handler    => False,
                                  Cleanup_Depth => Cleanup_Depth (Ctx)));
                              Emit_Default_Init_Array_Loop
                                (To_String (Data_Ptr), To_String (Tot_E), Elem_T, Elem_TI, Act_Tasks => False, Skip_Fin_Reg => True);
                              Handler_Vecs.Delete_Last (Ctx.Handlers);
                              Ctx.Cur_Master_Reg := Saved_M;
                              if not Is_Terminated (Ctx.E) then
                                 declare
                                    Err_S : constant String := Next_Reg (Ctx.E, "taer");
                                 begin
                                    Emit_Entry_Alloca (Ctx.E, Err_S & " = alloca ptr, align 8");
                                    Emit_Inst (Ctx.E, "store.ptr null, " & Err_S & ", align 8");
                                    Emit_Task_Action_On_Array
                                      (To_String (Data_Ptr), To_String (Tot_E), Elem_T, Elem_TI,
                                       "@__ada_task_activate", Err_Slot => Err_S);
                                    Emit_Reraise_If_Act_Err (Err_S);
                                 end;
                                 Emit_Term (Ctx.E, "jmp " & Dn_L);
                              end if;
                              Emit_Label (Ctx.E, Unw_L, Exn_R & ": ptr");
                              Emit_Task_Action_On_Array (To_String (Data_Ptr), To_String (Tot_E), Elem_T, Elem_TI, "@__ada_task_abort");
                              Emit_Raise_Occurrence (Ctx, Exn_R);
                              Emit_Label (Ctx.E, Dn_L);
                           end;
                        else
                           Emit_Default_Init_Array_Loop
                             (To_String (Data_Ptr), To_String (Tot_E), Elem_T, Elem_TI, Act_Tasks => False, Skip_Fin_Reg => True);
                           Ctx.Cur_Master_Reg := Saved_M;
                        end if;
                     end;

                     if Des_Is_Uncon_Arr then
                        declare
                           Desc_Ptr : Unbounded_String;
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Img (Arr_Desc_Size) & ", 8", "ptr", Desc_Ptr);
                           A95_CG_Expr.Arrays.Emit_Store_Arr_Desc (Ctx, To_String (Desc_Ptr), To_String (Data_Ptr), Firsts, Lasts, ND);
                           if Type_Has_Controlled_Parts (Ctx, Elem_T) then
                              Register_Heap_Finalizer (Ctx, Acc_T, To_String (Desc_Ptr), Alloc_T);
                           end if;
                           Res.Reg := Desc_Ptr;
                           return Res;
                        end;
                     else
                        if Type_Has_Controlled_Parts (Ctx, Elem_T) then
                           Register_Heap_Finalizer (Ctx, Acc_T, To_String (Data_Ptr), Alloc_T);
                        end if;
                        Res.Reg := Data_Ptr;
                        return Res;
                     end if;
                  end;

               elsif Alloc_TI.Kind = TK_Task or else Is_Task_Type (Alloc_T) then
                  declare
                     Heap_Ptr  : Unbounded_String;
                     Saved_M   : Unbounded_String;
                     Task_Subt : Node_Id := Alloc_T;
                     TH        : Unbounded_String;
                  begin
                     if Node_Valid (Constr) and then Node_Valid (Sub_Ind) then
                        Task_Subt := Sub_Ind;
                     end if;
                     Enter_Acc_Master (Saved_M);
                     TH := To_Unbounded_String (A95_CG_Stmt.Conc.Emit_Create_Task (Ctx, Task_Subt, Activate_Now => True));
                     Ctx.Cur_Master_Reg := Saved_M;
                     Emit_Pool_Or_Heap_Alloc ("8", "8", Heap_Ptr);
                     Emit_Inst (Ctx.E, "store.ptr " & To_String (TH) & ", " & To_String (Heap_Ptr) & ", align 8");
                     Res.Reg := Heap_Ptr;
                     return Res;
                  end;

               else
                  declare
                     Sz       : Positive          := 1;
                     Al       : constant Positive := Safe_Align (Alloc_TI.Align);
                     Heap_Ptr : Unbounded_String;
                     Has_DC   : constant Boolean :=
                       Node_Valid (Constr) and then Get_Node (Constr).Constraint_Kind = A_Discriminant_Constraint;

                     type Pre_Disc_Val is record
                        D_Idx   : Positive := 1;
                        Val_Reg : Unbounded_String;
                        Val64   : Unbounded_String;
                     end record;
                     package Pre_Disc_Vecs is new A95_Containers.Vectors (Positive, Pre_Disc_Val);
                     DComps    : Comp_Vecs.Vector;
                     Pre_Discs : Pre_Disc_Vecs.Vector;
                  begin
                     if Alloc_TI.Byte_Size > 0 then
                        Sz := Alloc_TI.Byte_Size;
                     end if;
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
                                 for K in 1 .. Natural (Comp_Vecs.Length (DComps)) loop
                                    if Comp_Vecs.Element (DComps, K).Def_Node = SDef or else Comp_Vecs.Element (DComps, K).Decl_Node = SDef then
                                       return K;
                                    end if;
                                 end loop;
                              end if;
                              for K in 1 .. Natural (Comp_Vecs.Length (DComps)) loop
                                 if Node_Valid (Comp_Vecs.Element (DComps, K).Def_Node)
                                   and then To_Lower (Name_Text (Get_Node (Comp_Vecs.Element (DComps, K).Def_Node).Name)) = SNm
                                 then
                                    return K;
                                 end if;
                              end loop;
                              return 0;
                           end Find_Disc_By_Name;

                           procedure Eval_Pre_Disc (D_Idx : Positive; Expr_N : Node_Id) is
                              DC   : constant Comp_Entry := Comp_Vecs.Element (DComps, D_Idx);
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
                              Pre_Disc_Vecs.Append (Pre_Discs, (D_Idx   => D_Idx,
                                                 Val_Reg => To_Unbounded_String (CV),
                                                 Val64   => To_Unbounded_String (V64)));
                           end Eval_Pre_Disc;
                        begin
                           Collect_Record_Components (Ctx, Alloc_T, Comps);
                           for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                              declare
                                 C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                              begin
                                 if C.Is_Disc then
                                    Comp_Vecs.Append (DComps, C);
                                 end if;
                              end;
                           end loop;

                           for I in 1 .. List_Length (Assocs) loop
                              declare
                                 As_N : constant Node_Id  := List_Item (Assocs, I);
                                 As_R : constant Node_Rec := Get_Node (As_N);
                                 CLen : constant Natural  := List_Length (As_R.L1);
                              begin
                                 if CLen = 0 then
                                    Pos_Idx := Pos_Idx + 1;
                                    if Pos_Idx <= Natural (Comp_Vecs.Length (DComps)) then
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
                           if Ctx.Enable_Checks and then Node_Valid (Acc_T) and then not Pre_Disc_Vecs.Is_Empty (Pre_Discs) then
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
                                             AExpr  : Node_Id           := AA_N;
                                             AD_Idx : Natural := 0;
                                          begin
                                             if AAR.Elem_Kind = An_Association then
                                                AExpr := AAR.C2;
                                             end if;
                                             if AAR.Elem_Kind = An_Association and then List_Length (AAR.L1) >= 1 then
                                                AD_Idx := Find_Disc_By_Name (List_Item (AAR.L1, 1));
                                             elsif AAR.Elem_Kind = An_Association and then Node_Valid (AAR.C1) then
                                                AD_Idx := Find_Disc_By_Name (AAR.C1);
                                             elsif K <= Natural (Comp_Vecs.Length (DComps)) then
                                                AD_Idx := K;
                                             end if;
                                             if AD_Idx > 0 then
                                                for PDI in 1 .. Natural (Pre_Disc_Vecs.Length (Pre_Discs)) loop
                                                   declare
                                                      PD : constant Pre_Disc_Val := Pre_Disc_Vecs.Element (Pre_Discs, PDI);
                                                   begin
                                                      if PD.D_Idx = AD_Idx then
                                                         declare
                                                            Exp64 : Unbounded_String;
                                                            Neq   : constant String := Next_Reg (Ctx.E, "aldc");
                                                         begin
                                                            if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, AA_N) then
                                                               Exp64 := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, AA_N);
                                                            else
                                                               declare
                                                                  DC  : constant Comp_Entry := Comp_Vecs.Element (DComps, AD_Idx);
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
                                                   end;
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

                     Emit_Pool_Or_Heap_Alloc (Img (Sz), Img (Al), Heap_Ptr);
                     Emit_Inst (Ctx.E, "memset " & To_String (Heap_Ptr) & ", 0, " & Img (Sz) & ", align " & Img (Al));

                     -- Store already-evaluated discriminants BEFORE default-init (so variant & disc-dep arrays see them!)
                     if Has_DC then
                        for PDI in 1 .. Natural (Pre_Disc_Vecs.Length (Pre_Discs)) loop
                           declare
                              PD      : constant Pre_Disc_Val := Pre_Disc_Vecs.Element (Pre_Discs, PDI);
                              DC      : constant Comp_Entry   := Comp_Vecs.Element (DComps, PD.D_Idx);
                              DTI     : constant Type_Info    := Get_Type_Info (Ctx, DC.Comp_Type);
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
                           Saved_M   : Unbounded_String;
                           Has_Tasks : constant Boolean := Type_Has_Tasks (Ctx, Alloc_T);
                        begin
                           Enter_Acc_Master (Saved_M);
                           -- RM 9.2(4)-(5): Create ALL task components first, then activate ONLY
                           -- those newly-created tasks (and abort them on exception during init)!
                           if Has_Tasks then
                              declare
                                 Unw_L : constant String := Next_Label (Ctx.E, "talu");
                                 Dn_L  : constant String := Next_Label (Ctx.E, "tald");
                                 Exn_R : constant String := Next_Reg (Ctx.E, "tale");
                              begin
                                 Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
                                     Current_Exn   => Null_Unbounded_String,
                                     In_Handler    => False,
                                     Cleanup_Depth => Cleanup_Depth (Ctx)));
                                 Emit_Default_Init_Impl
                                   (Ctx            => Ctx,
                                    Dst_Ptr        => To_String (Heap_Ptr),
                                    Dst_Type       => Alloc_T,
                                    Activate_Tasks => False,
                                    Skip_Fin_Reg   => True,
                                    Skip_Discs     => Has_DC);
                                 Handler_Vecs.Delete_Last (Ctx.Handlers);
                                 Ctx.Cur_Master_Reg := Saved_M;
                                 if not Is_Terminated (Ctx.E) then
                                    declare
                                       Err_S : constant String := Next_Reg (Ctx.E, "taer");
                                    begin
                                       Emit_Entry_Alloca (Ctx.E, Err_S & " = alloca ptr, align 8");
                                       Emit_Inst (Ctx.E, "store.ptr null, " & Err_S & ", align 8");
                                       Emit_Task_Action_On_Obj
                                         (To_String (Heap_Ptr), Alloc_T,
                                          "@__ada_task_activate", Err_Slot => Err_S);
                                       Emit_Reraise_If_Act_Err (Err_S);
                                    end;
                                    Emit_Term (Ctx.E, "jmp " & Dn_L);
                                 end if;
                                 Emit_Label (Ctx.E, Unw_L, Exn_R & ": ptr");
                                 Emit_Task_Action_On_Obj (To_String (Heap_Ptr), Alloc_T, "@__ada_task_abort");
                                 Emit_Raise_Occurrence (Ctx, Exn_R);
                                 Emit_Label (Ctx.E, Dn_L);
                              end;
                           else
                              Emit_Default_Init_Impl
                                (Ctx            => Ctx,
                                 Dst_Ptr        => To_String (Heap_Ptr),
                                 Dst_Type       => Alloc_T,
                                 Activate_Tasks => False,
                                 Skip_Fin_Reg   => True,
                                 Skip_Discs     => Has_DC);
                              Ctx.Cur_Master_Reg := Saved_M;
                           end if;
                        end;
                     end if;

                     if Type_Has_Controlled_Parts (Ctx, Alloc_T) then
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
     (Ctx            : Context;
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

      -- 1. Access type -> null; Ada.Exceptions.Exception_Id -> Null_Id (0)
      if TI.Kind = TK_Scalar then
         if Is_Access (Dst_Type) then
            if Is_Access_To_Subprogram (Dst_Type) then
               Emit_Inst (Ctx.E, "memset " & Dst_Ptr & ", 0, 16, align 8");
            else
               Emit_Inst (Ctx.E, "store.ptr null, " & Dst_Ptr & ", align 8");
            end if;
         elsif Is_Exception_Id_Type (Dst_Type) then
            Emit_Inst (Ctx.E, "store." & To_String (TI.Pir_Type) & " 0, " & Dst_Ptr & ", align " & Img (Safe_Align (TI.Align)));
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
         declare
            Saved_Fin : constant Unbounded_String := Ctx.Cur_Fin_Reg;
         begin
            if Skip_Fin_Reg then
               Ctx.Cur_Fin_Reg := Null_Unbounded_String;
            end if;
            A95_CG_Stmt.Conc.Emit_Init_Protected (Ctx, Dst_Ptr, Dst_Type);
            Ctx.Cur_Fin_Reg := Saved_Fin;
         end;
         -- Emit_Init_Protected already initialized discriminants (using explicit constraints
         -- or defaults) and private components without inline discriminant constraints.
         -- Apply inline discriminant constraints (e.g. `C1 : Rec (D3, 1)`) on private
         -- components without default expressions (RM 3.8(18/1)).
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Dst_Type, Comps);
            for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
               begin
                  if not C.Is_Disc and then not Node_Valid (C.Default_Expr) then
                     declare
                        Comp_Sub : constant Node_Id := Component_Subtype_Indication (C);
                     begin
                        if Node_Valid (Comp_Sub)
                          and then Node_Valid (Get_Node (Comp_Sub).C2)
                          and then Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Discriminant_Constraint
                        then
                           declare
                              Found : Boolean;
                              FE    : Field_Entry;
                           begin
                              Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                              if Found then
                                 Emit_Default_Init
                                   (Ctx, Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset),
                                    Comp_Sub, Activate_Tasks, Skip_Fin_Reg);
                              end if;
                           end;
                        end if;
                     end;
                  end if;
               end;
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
            Comps          : Comp_Vecs.Vector;
            Has_Ctrl_Var   : constant Boolean := Record_Has_Controlled_Variant (Ctx, Dst_Type);
            Child_Skip_Fin : constant Boolean := Skip_Fin_Reg or else Has_Ctrl_Var;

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
                  Has_IC : constant Boolean := Node_Valid (IC_Node);
                  ND     : Positive         := 1;
                  Elem_T : Node_Id;
               begin
                  if Has_IC and then List_Length (Get_Node (IC_Node).L1) > 0 then
                     ND := List_Length (Get_Node (IC_Node).L1);
                  elsif Comp_TI.NDims > 0 then
                     ND := Comp_TI.NDims;
                  end if;
                  if Node_Valid (Comp_TI.Elem_Type)
                    and then Get_Node (Comp_TI.Elem_Type).Def_Kind = A_Subtype_Indication
                  then
                     Elem_T := Comp_TI.Elem_Type;
                  else
                     Elem_T := Array_Component_Type (C.Comp_Type);
                  end if;
                  declare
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
                                Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned;
                        begin
                           if Node_Str_Maps.Contains (Ctx.Dyn_Sub_Lo, Rng) and then Node_Str_Maps.Contains (Ctx.Dyn_Sub_Hi, Rng) then
                              -- Bounds already evaluated & checked at record type elaboration (RM 3.8(18))
                              Firsts (D) := Node_Str_Maps.Element (Ctx.Dyn_Sub_Lo, Rng);
                              Lasts (D)  := Node_Str_Maps.Element (Ctx.Dyn_Sub_Hi, Rng);
                           else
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
                  -- RM 7.6.1(9): Default-initialized controlled record components must be
                  -- registered for finalization just like components initialized via Initialize.
                  if not Child_Skip_Fin and then Type_Has_Controlled_Parts (Ctx, C.Comp_Type) then
                     declare
                        Found : Boolean;
                        FE    : Field_Entry;
                     begin
                        Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                        if Found then
                           Emit_Register_Finalizer (Ctx, Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset), C.Comp_Type);
                        end if;
                     end;
                  end if;
               elsif Comp_TI.Kind = TK_Unconstrained_Array
                 or else (Comp_TI.Kind = TK_Constrained_Array and then Comp_TI.Is_Dynamic)
               then
                  declare
                     Found : Boolean;
                     FE    : Field_Entry;
                  begin
                     Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                     if Found and then not Field_Is_Inline_Array (FE, Comp_TI) then
                        Init_Dyn_Arr_Component (C, Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset));
                     end if;
                  end;
               elsif Type_Needs_Default_Init (Ctx, C.Comp_Type) then
                  declare
                     Found    : Boolean;
                     FE       : Field_Entry;
                     Comp_Sub : constant Node_Id := Component_Subtype_Indication (C);
                     Init_T   : Node_Id          := C.Comp_Type;
                  begin
                     if Node_Valid (Comp_Sub)
                       and then Get_Node (Get_Node (Comp_Sub).C2).Constraint_Kind = A_Discriminant_Constraint
                     then
                        Init_T := Comp_Sub;
                     end if;
                     Lookup_Field (Ctx, Dst_Type, C.Def_Node, Found, FE);
                     if Found then
                        Emit_Default_Init (Ctx, Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset), Init_T, Activate_Tasks, Child_Skip_Fin);
                     end if;
                  end;
               end if;
            end Init_Single_Comp;

            procedure Walk_Init_Vars is new Walk_Record_Variants (Init_Single_Comp);

            -- Save/restore temporary discriminant bindings in Ctx.Vars so discriminant-dependent
            -- component constraints (e.g. Data : Vec (1 .. Len)) and default exprs can reference them!
            type Saved_Disc_Entry is record
               Key      : Node_Id := Nil_Node_Id;
               Had_Prev : Boolean := False;
               Prev_Val : Var_Info;
            end record;
            package Saved_Disc_Vecs is new A95_Containers.Vectors (Positive, Saved_Disc_Entry);
            Saved_Discs : Saved_Disc_Vecs.Vector;
            Has_Sub_DC  : Boolean := False;
            Sub_DC      : Node_Id := Nil_Node_Id;
         begin
            Collect_Record_Components (Ctx, Dst_Type, Comps);

            -- 5a. Apply subtype or derived-type discriminant constraint (if Dst_Type carries one) or defaults
            if not Skip_Discs then
               declare
                  Probe : Node_Id := Dst_Type;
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
                              P_Next : constant Node_Id := Resolve_Type_Mark (Get_Node (PR.C2).C1);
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
                              P_Next : constant Node_Id := Resolve_Type_Mark (PR.C1);
                           begin
                              exit when not Node_Valid (P_Next) or else P_Next = Probe;
                              Probe := P_Next;
                           end;
                        else
                           declare
                              Full_P : constant Node_Id := Full_Type_Decl (Probe);
                              FPR    : Node_Rec         := PR;
                           begin
                              if Node_Valid (Full_P) then
                                 FPR := Get_Node (Full_P);
                              end if;
                              -- RM 3.7(18): If the derived type declares its own discriminant part
                              -- (e.g. `type Child (D : Natural) is new Parent (D)`), its parent
                              -- discriminant constraint constrains Parent in terms of Child's own
                              -- discriminants and is NOT a subtype constraint on Child itself!
                              if Node_Valid (FPR.C1)
                                and then Get_Node (FPR.C1).Def_Kind = A_Known_Discriminant_Part
                              then
                                 exit;
                              end if;
                              if Node_Valid (FPR.C2)
                                and then Get_Node (FPR.C2).Def_Kind = A_Type_Definition
                                and then (Get_Node (FPR.C2).Type_Kind = A_Derived_Type_Definition or else Get_Node (FPR.C2).Type_Kind = A_Derived_Record_Extension_Definition)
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
                                       P_Next : constant Node_Id := Resolve_Type_Mark (Par_Sub);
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
                     for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                        declare
                           C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                        begin
                           if C.Is_Disc then
                              Comp_Vecs.Append (DComps, C);
                           end if;
                        end;
                     end loop;
                     Populate_Record_Assocs (Ctx, Dst_Ptr, Dst_Type, Get_Node (Sub_DC).L1, DComps, DComps);
                  end;
               else
                  for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                     declare
                        C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                     begin
                        if C.Is_Disc then
                           Init_Single_Comp (C);
                        end if;
                     end;
                  end loop;
               end if;
            end if;

            -- 5b. Bind initialized discriminants AND current-instance record type marks
            -- (RM 8.6(17), e.g. `C : R3 (R2'Access)` or inherited `Vehicle'Access`)
            -- in Ctx.Vars during non-discriminant component init
            declare
               procedure Bind_Cur_Inst_Key (K : Node_Id) is
                  VI : Var_Info;
                  SE : Saved_Disc_Entry;
               begin
                  if not Node_Valid (K) then
                     return;
                  end if;
                  VI.Kind     := VK_Param_Ptr;
                  VI.Pir_Name := To_Unbounded_String (Dst_Ptr);
                  VI.Pir_Type := To_Unbounded_String ("ptr");
                  VI.Ada_Type := Dst_Type;
                  VI.Align    := Safe_Align (TI.Align);
                  SE.Key      := K;
                  if Var_Maps.Contains (Ctx.Vars, K) then
                     SE.Had_Prev := True;
                     SE.Prev_Val := Var_Maps.Element (Ctx.Vars, K);
                  end if;
                  Saved_Disc_Vecs.Append (Saved_Discs, SE);
                  Var_Maps.Include (Ctx.Vars, K, VI);
               end Bind_Cur_Inst_Key;

               Cur_R : Node_Id := Unwrap_Record_Decl (Dst_Type);
               Depth : Natural := 0;
            begin
               Bind_Cur_Inst_Key (Dst_Type);
               Bind_Cur_Inst_Key (First_Def_Name (Dst_Type));
               while Node_Valid (Cur_R) and then Depth < 64 loop
                  Bind_Cur_Inst_Key (Cur_R);
                  Bind_Cur_Inst_Key (First_Def_Name (Cur_R));
                  if Node_Valid (Get_Node (Cur_R).Sem_Decl) then
                     Bind_Cur_Inst_Key (Get_Node (Cur_R).Sem_Decl);
                     Bind_Cur_Inst_Key (First_Def_Name (Get_Node (Cur_R).Sem_Decl));
                  end if;
                  Cur_R := Get_Parent_Record_Type (Ctx, Cur_R);
                  Depth := Depth + 1;
               end loop;
            end;

            for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
               begin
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
                              if Var_Maps.Contains (Ctx.Vars, C.Def_Node) then
                                 SE.Had_Prev := True;
                                 SE.Prev_Val := Var_Maps.Element (Ctx.Vars, C.Def_Node);
                              end if;
                              Saved_Disc_Vecs.Append (Saved_Discs, SE);
                              Var_Maps.Include (Ctx.Vars, C.Def_Node, VI);
                           end;
                        end if;
                     end;
                  end if;
               end;
            end loop;

            -- 5b2. Propagate derived parent discriminant constraints into Dst_Ptr & Ctx.Vars
            -- (e.g. `type Derived2 (D : Int) is new Parent (D1 => D, D2 => D, B => False)`),
            -- even when Skip_Discs = True (caller already stored D into Dst_Ptr)!
            declare
               Parent_Added : Node_Vecs.Vector;
            begin
               Bind_Parent_Disc_Aliases (Ctx, Dst_Type, Parent_Added, Store_Ptr => Dst_Ptr);
               for KI in 1 .. Natural (Node_Vecs.Length (Parent_Added)) loop
                  declare
                     SE : Saved_Disc_Entry;
                  begin
                     SE.Key      := Node_Vecs.Element (Parent_Added, KI);
                     SE.Had_Prev := False;
                     Saved_Disc_Vecs.Append (Saved_Discs, SE);
                  end;
               end loop;
            end;

            -- 5c. Initialize non-discriminant, non-variant components:
            -- RM 7.6(12): components without per-object access discriminant constraints first,
            -- then components with per-object access discriminant constraints in declaration order!
            for Want_Acc_Disc in Boolean loop
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if not C.Is_Disc and then not C.In_Variant
                       and then Comp_Has_Per_Object_Acc_Disc (C) = Want_Acc_Disc
                     then
                        Init_Single_Comp (C);
                     end if;
                  end;
               end loop;
            end loop;

            -- 5d. Default-initialize active variant parts along the record inheritance chain
            Walk_Init_Vars (Ctx, Dst_Type, Dst_Ptr, Dst_Type, Comps, "iv");

            -- 5e. Restore Ctx.Vars discriminant entries
            for SEI in 1 .. Natural (Saved_Disc_Vecs.Length (Saved_Discs)) loop
               declare
                  SE : constant Saved_Disc_Entry := Saved_Disc_Vecs.Element (Saved_Discs, SEI);
               begin
                  if SE.Had_Prev then
                     Var_Maps.Include (Ctx.Vars, SE.Key, SE.Prev_Val);
                  else
                     Var_Maps.Exclude (Ctx.Vars, SE.Key);
                  end if;
               end;
            end loop;
            -- 5f. Outer controlled Initialize & register (components already initialized & registered above!).
            -- RM 7.6.1(10), 9.8(5,7): Register the finalizer while still abort-deferred so an abort
            -- completing right after Initialize still finalizes the initialized object.
            if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem, Dst_Type) then
               Emit_Controlled_Init
                 (Ctx, Dst_Ptr, Dst_Type,
                  Register_Fin  => not Skip_Fin_Reg,
                  Register_Deep => not Skip_Fin_Reg and then Has_Ctrl_Var);
            elsif not Skip_Fin_Reg and then Has_Ctrl_Var then
               Emit_Register_Finalizer (Ctx, Dst_Ptr, Dst_Type);
            end if;
         end;
         return;
      end if;

      -- 6. Constrained Array -> elementwise default-init loop if needed
      if TI.Kind = TK_Constrained_Array then
         declare
            Elem_T : Node_Id;
         begin
            if Node_Valid (TI.Elem_Type)
              and then Get_Node (TI.Elem_Type).Elem_Kind = A_Definition
              and then Get_Node (TI.Elem_Type).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (TI.Elem_Type).C2)
            then
               Elem_T := TI.Elem_Type;
            else
               Elem_T := Array_Component_Type (Dst_Type);
            end if;
            declare
               Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
            begin
               if Type_Needs_Default_Init (Ctx, Elem_T) then
                  declare
                     ND     : Positive := 1;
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
                     if TI.NDims > 0 then
                        ND := TI.NDims;
                     end if;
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
         end;
      end if;
   end Emit_Default_Init_Impl;

   procedure Emit_Default_Init
     (Ctx            : Context;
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

   procedure Emit_Copy_Composite_Impl
     (Ctx             : Context;
      Dst_Ptr         : String;
      Src             : Expr_Val;
      Dst_Type        : Node_Id;
      Is_Assign       : Boolean := False;
      Register_Fin    : Boolean := True;
      Dst_Constrained : Boolean := False;
      Skip_Adjust     : Boolean := False)
   is
      Dst_TI          : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
      Src_P           : constant String    := To_String (Src.Reg);
      Is_Arr_Temp_Dst : constant Boolean   :=
        Dst_Ptr'Length >= 4 and then Dst_Ptr (Dst_Ptr'First .. Dst_Ptr'First + 3) = "%ep_";
      Eff_Skip_Adjust : constant Boolean   :=
        not Is_Assign
        and then (Skip_Adjust
                  or else (Is_Arr_Temp_Dst
                           and then Is_Agg_Temp_Reg (Src_P)
                           and then (Dst_TI.Is_Controlled
                                     or else Is_Controlled_Type (Ctx.Sem, Dst_Type))));
   begin
      -- 1. Class-wide T'Class copy (dynamic size via @__ada_tag_size;
      --    dispatches controlled Finalize/Adjust via @AdaTagRec slots 12..13 even when root is non-controlled)
      if Dst_TI.Kind = TK_Class_Wide or else Is_Class_Wide (Dst_Type) then
         declare
            Src_Tag : constant String := Next_Reg (Ctx.E, "cstag");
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

            if Is_Assign then
               declare
                  Not_Self  : constant String := Next_Reg (Ctx.E, "cnself");
                  NonSelf_L : constant String := Next_Label (Ctx.E, "cw_cpy");
                  Self_L    : constant String := Next_Label (Ctx.E, "cw_slf");
                  Unw_L     : constant String := Next_Label (Ctx.E, "cw_unw");
                  S_Unw_L   : constant String := Next_Label (Ctx.E, "cw_suw");
                  Done_L    : constant String := Next_Label (Ctx.E, "cw_dn");
                  Exn_R     : constant String := Next_Reg (Ctx.E, "cwex");
                  Exn_S     : constant String := Next_Reg (Ctx.E, "cwes");
                  SS_Mark   : Unbounded_String;
                  Tmp_Sz    : constant String := Next_Reg (Ctx.E, "cwtsz");
                  Tmp_P     : Unbounded_String;
               begin
                  Emit_Inst (Ctx.E, Not_Self & " = cmp_ne.ptr " & Dst_Ptr & ", " & Src_P);
                  Emit_Term (Ctx.E, "br " & Not_Self & ", " & NonSelf_L & ", " & Self_L);

                  Emit_Label (Ctx.E, NonSelf_L);
                  -- RM 9.8(11): Controlled assignment is abort-deferred
                  Emit_Abort_Defer (Ctx);
                  Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
                      Current_Exn   => Null_Unbounded_String,
                      In_Handler    => False,
                      Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
                  Emit_Deep_Finalize (Ctx, Dst_Ptr, Dst_Type);
                  Emit_Guarded_Memmove (Ctx, Dst_Ptr, Src_P, To_String (Dyn_Sz), 8);
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  Handler_Vecs.Delete_Last (Ctx.Handlers);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Abort_Undefer (Ctx);
                     Emit_Term (Ctx.E, "jmp " & Done_L);
                  end if;

                  -- RM 7.6(17), 5.2(12-16): Self-assignment X := X must copy to temp before Finalize
                  Emit_Label (Ctx.E, Self_L);
                  Emit_Abort_Defer (Ctx);
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "ptr", SS_Mark, Nounwind => True);
                  Emit_Inst (Ctx.E, Tmp_Sz & " = max_s.i64 " & To_String (Dyn_Sz) & ", 8");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Tmp_Sz & ", 8", "ptr", Tmp_P, Nounwind => True);
                  Emit_Guarded_Memmove (Ctx, To_String (Tmp_P), Src_P, To_String (Dyn_Sz), 8);
                  Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (S_Unw_L),
                      Current_Exn   => Null_Unbounded_String,
                      In_Handler    => False,
                      Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
                  Emit_Deep_Finalize (Ctx, Dst_Ptr, Dst_Type);
                  Emit_Guarded_Memmove (Ctx, Dst_Ptr, To_String (Tmp_P), To_String (Dyn_Sz), 8);
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  Handler_Vecs.Delete_Last (Ctx.Handlers);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mark), Nounwind => True);
                     Emit_Abort_Undefer (Ctx);
                     Emit_Term (Ctx.E, "jmp " & Done_L);
                  end if;

                  Emit_Label (Ctx.E, S_Unw_L, Exn_S & ": ptr");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mark), Nounwind => True);
                  Emit_Abort_Undefer (Ctx);
                  Emit_Raise_Occurrence (Ctx, Exn_S);

                  Emit_Label (Ctx.E, Unw_L, Exn_R & ": ptr");
                  Emit_Abort_Undefer (Ctx);
                  Emit_Raise_Occurrence (Ctx, Exn_R);

                  Emit_Label (Ctx.E, Done_L);
               end;
            else
               Emit_Guarded_Memmove (Ctx, Dst_Ptr, Src_P, To_String (Dyn_Sz), 8);
               if Eff_Skip_Adjust then
                  if Register_Fin and then not (not Skip_Adjust and then Is_Arr_Temp_Dst) then
                     Emit_Register_Finalizer (Ctx, Dst_Ptr, Dst_Type);
                  end if;
               else
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type, Register_Fin => Register_Fin);
               end if;
            end if;
            return;
         end;
      end if;

      -- 2. Constrained & Unconstrained Arrays (length check + sliding)
      if (Dst_TI.Kind = TK_Constrained_Array or else Dst_TI.Kind = TK_Unconstrained_Array) then
         declare
            ND     : Positive := 1;
            Elem_T : Node_Id;
         begin
            if Dst_TI.NDims > 0 then
               ND := Dst_TI.NDims;
            elsif Src.NDims > 0 then
               ND := Src.NDims;
            end if;
            if Node_Valid (Dst_TI.Elem_Type)
              and then Get_Node (Dst_TI.Elem_Type).Elem_Kind = A_Definition
              and then Get_Node (Dst_TI.Elem_Type).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (Dst_TI.Elem_Type).C2)
            then
               Elem_T := Dst_TI.Elem_Type;
            else
               Elem_T := Array_Component_Type (Dst_Type);
            end if;
            declare
               Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
               Elem_Sz : constant Natural   := Elem_Storage_Size (Elem_TI);
               Elem_Al : Positive           := 1;
               Dst_Val : Expr_Val;
               Firsts  : Str_Array;
               Lasts   : Str_Array;
               Tot_E   : Unbounded_String;
               Tot_B   : Unbounded_String;
            begin
               if not Dst_TI.Is_Bit_Packed then
                  Elem_Al := Safe_Align (Elem_Storage_Align (Elem_TI));
               end if;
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

            if Type_Has_Controlled_Parts (Ctx, Elem_T) then
               if Is_Assign then
                  -- RM 5.2(14), 7.6.1(14), 9.8(11): Abort-deferred overlap-safe controlled array
                  -- assignment. Iterate in reverse when Dst_Ptr > Src_P so unread source elements
                  -- are preserved, and trap per-element exceptions into Fail_S so every element finalizes.
                  declare
                     IV_Slot : constant String := Next_Reg (Ctx.E, "aciv");
                     St_Slot : constant String := Next_Reg (Ctx.E, "acst");
                     Fail_S  : constant String := Next_Reg (Ctx.E, "acfs");
                     Has_E   : constant String := Next_Reg (Ctx.E, "ache");
                     Rev_C   : constant String := Next_Reg (Ctx.E, "acrv");
                     Init_R  : constant String := Next_Reg (Ctx.E, "acr0");
                     Dir_L   : constant String := Next_Label (Ctx.E, "ac_dr");
                     Rev_L   : constant String := Next_Label (Ctx.E, "ac_rv");
                     Fwd_L   : constant String := Next_Label (Ctx.E, "ac_fw");
                     Hdr_L   : constant String := Next_Label (Ctx.E, "ac_h");
                     Bdy_L   : constant String := Next_Label (Ctx.E, "ac_b");
                     Fl_L    : constant String := Next_Label (Ctx.E, "ac_fl");
                     Stp_L   : constant String := Next_Label (Ctx.E, "ac_st");
                     End_L   : constant String := Next_Label (Ctx.E, "ac_e");
                     Cur_I   : constant String := Next_Reg (Ctx.E, "aci");
                     Ge0     : constant String := Next_Reg (Ctx.E, "acge");
                     LtN     : constant String := Next_Reg (Ctx.E, "aclt");
                     Cond    : constant String := Next_Reg (Ctx.E, "acc");
                     Exn_R   : constant String := Next_Reg (Ctx.E, "acex");
                     Cur_I2  : constant String := Next_Reg (Ctx.E, "aci2");
                     Stp_V   : constant String := Next_Reg (Ctx.E, "acsv");
                     Nxt_I   : constant String := Next_Reg (Ctx.E, "acni");
                     Fail_V  : constant String := Next_Reg (Ctx.E, "acfv");
                     Is_F    : constant String := Next_Reg (Ctx.E, "acfb");
                  begin
                     Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                     Emit_Entry_Alloca (Ctx.E, St_Slot & " = alloca.ptr 8, align 8");
                     Emit_Entry_Alloca (Ctx.E, Fail_S & " = alloca i8, align 1");
                     Emit_Inst (Ctx.E, "store.i8 0, " & Fail_S & ", align 1");
                     Emit_Abort_Defer (Ctx);

                     Emit_Inst (Ctx.E, Has_E & " = cmp_gt_s.i64 " & To_String (Tot_E) & ", 0");
                     Emit_Term (Ctx.E, "br " & Has_E & ", " & Dir_L & ", " & End_L);

                     Emit_Label (Ctx.E, Dir_L);
                     Emit_Inst (Ctx.E, Rev_C & " = cmp_gt_u.ptr " & Dst_Ptr & ", " & Src_P);
                     Emit_Term (Ctx.E, "br " & Rev_C & ", " & Rev_L & ", " & Fwd_L);

                     Emit_Label (Ctx.E, Rev_L);
                     Emit_Inst (Ctx.E, Init_R & " = sub.i64 " & To_String (Tot_E) & ", 1");
                     Emit_Inst (Ctx.E, "store.i64 " & Init_R & ", " & IV_Slot & ", align 8");
                     Emit_Inst (Ctx.E, "store.i64 -1, " & St_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_L);

                     Emit_Label (Ctx.E, Fwd_L);
                     Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                     Emit_Inst (Ctx.E, "store.i64 1, " & St_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_L);

                     Emit_Label (Ctx.E, Hdr_L);
                     Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                     Emit_Inst (Ctx.E, Ge0 & " = cmp_ge_s.i64 " & Cur_I & ", 0");
                     Emit_Inst (Ctx.E, LtN & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                     Emit_Inst (Ctx.E, Cond & " = and.i8 " & Ge0 & ", " & LtN);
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
                        Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Fl_L),
                            Current_Exn   => Null_Unbounded_String,
                            In_Handler    => False,
                            Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
                        Emit_Copy_Composite_Impl
                          (Ctx, DP, SV, Elem_T,
                           Is_Assign    => True,
                           Register_Fin => Register_Fin,
                           Skip_Adjust  => Eff_Skip_Adjust);
                        Handler_Vecs.Delete_Last (Ctx.Handlers);
                        if not Is_Terminated (Ctx.E) then
                           Emit_Term (Ctx.E, "jmp " & Stp_L);
                        end if;
                     end;

                     Emit_Label (Ctx.E, Fl_L, Exn_R & ": ptr");
                     Emit_Inst (Ctx.E, "store.i8 1, " & Fail_S & ", align 1");
                     Emit_Term (Ctx.E, "jmp " & Stp_L);

                     Emit_Label (Ctx.E, Stp_L);
                     Emit_Inst (Ctx.E, Cur_I2 & " = load.i64 " & IV_Slot & ", align 8");
                     Emit_Inst (Ctx.E, Stp_V & " = load.i64 " & St_Slot & ", align 8");
                     Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I2 & ", " & Stp_V);
                     Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_L);

                     Emit_Label (Ctx.E, End_L);
                     Emit_Abort_Undefer (Ctx);
                     Emit_Inst (Ctx.E, Fail_V & " = load.i8 " & Fail_S & ", align 1");
                     Emit_Inst (Ctx.E, Is_F & " = cmp_ne.i8 " & Fail_V & ", 0");
                     Emit_Check_Fail_If (Ctx, Is_F, Program_Error_Tag (Ctx));
                  end;
               else
                  -- Elementwise controlled initialization copy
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
                        Emit_Copy_Composite_Impl
                          (Ctx, DP, SV, Elem_T,
                           Is_Assign    => False,
                           Register_Fin => Register_Fin,
                           Skip_Adjust  => Eff_Skip_Adjust);
                     end;
                     Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                     Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                     Emit_Term (Ctx.E, "jmp " & Hdr_L);

                     Emit_Label (Ctx.E, End_L);
                  end;
               end if;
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
         end;
      end if;

      -- 3. Records & Tagged Records (including Controlled Finalize/Adjust, discriminant check,
      --    and RM 13.6 change-of-representation component-by-component copy)
      if Dst_TI.Kind = TK_Record or else Is_Record (Dst_Type) then
         declare
            Has_Ctrl : constant Boolean  := Type_Has_Controlled_Parts (Ctx, Dst_Type);
            Is_Tag   : constant Boolean  := Dst_TI.Is_Tagged or else Is_Tagged (Dst_Type);
            Sz       : constant Natural  := Dst_TI.Byte_Size;
            Al       : constant Positive := Safe_Align (Dst_TI.Align);
            Src_T    : Node_Id           := Dst_Type;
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
                  DP             : constant String  := Emit_Field_Addr (Ctx, Dst_Ptr, DFE.Byte_Offset);
                  SP             : constant String  := Emit_Field_Addr (Ctx, Src_P, SFE.Byte_Offset);
                  Arr_Desc_Bytes : constant Natural := 8 + 16 * Natural'Max (1, CTI.NDims);
               begin
                  if CTI.Kind = TK_Scalar then
                     declare
                        Val_R : constant String := Emit_Load_Scalar_Field (Ctx, SP, SFE, CTI, Comp.Comp_Type);
                     begin
                        Emit_Store_Scalar_Field (Ctx, DP, DFE, Val_R, CTI);
                     end;
                  elsif Field_Is_Inline_Array (DFE, CTI) and then Field_Is_Inline_Array (SFE, CTI) then
                     declare
                        CSz : constant Natural := Natural'Min (DFE.Field_Size, SFE.Field_Size);
                     begin
                        if CSz > 0 then
                           Emit_Inst (Ctx.E, "memmove " & DP & ", " & SP & ", " & Img (CSz) & ", align 1");
                        end if;
                     end;
                  elsif not Field_Is_Inline_Array (DFE, CTI)
                    and then not Field_Is_Inline_Array (SFE, CTI)
                    and then (CTI.Kind = TK_Unconstrained_Array
                              or else (CTI.Kind = TK_Constrained_Array
                                       and then (CTI.Is_Dynamic
                                                 or else (DFE.Field_Size = Arr_Desc_Bytes
                                                          and then SFE.Field_Size = Arr_Desc_Bytes
                                                          and then not Type_Has_Controlled_Parts (Ctx, Comp.Comp_Type)))))
                  then
                     Emit_Inst (Ctx.E, "memmove " & DP & ", " & SP & ", " & Img (Arr_Desc_Bytes) & ", align 8");
                  else
                     declare
                        SV : Expr_Val;
                     begin
                        SV.Kind     := EK_Addr;
                        SV.Reg      := To_Unbounded_String (SP);
                        SV.Ada_Type := Comp.Comp_Type;
                        SV.Pir_Type := CTI.Pir_Type;
                        if SFE.Has_Explicit_Offset then
                           SV.Align := 1;
                        else
                           SV.Align := Safe_Align (Elem_Storage_Align (CTI));
                        end if;
                        Emit_Copy_Composite (Ctx, DP, SV, Comp.Comp_Type, Is_Assign => Is_Assign, Register_Fin => False);
                     end;
                  end if;
               end;
            end Emit_Copy_Single_Comp_Rep;

            procedure Walk_Copy_Vars is new Walk_Record_Variants (Emit_Copy_Single_Comp_Rep);

            -- RM 5.2(15): Preserve _tag (0..7) AND never clobber tail padding where
            -- derived extension components may reside (e.g. view conversion assignment)!
            procedure Emit_Tagged_Record_Memmove (Src_Base : String) is
               Copy_End : Natural := 8;
            begin
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C  : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                     F  : Boolean;
                     FE : Field_Entry;
                  begin
                     Lookup_Field (Ctx, Dst_Type, C.Def_Node, F, FE);
                     if F then
                        declare
                           CTI     : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                           FSz     : Natural            := FE.Field_Size;
                           End_Off : Natural;
                        begin
                           if FSz = 0 then
                              FSz := Elem_Storage_Size (CTI);
                           end if;
                           End_Off := FE.Byte_Offset + FSz;
                           if End_Off > Copy_End then
                              Copy_End := End_Off;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
               if Copy_End > 8 then
                  Emit_Inst (Ctx.E, "memmove " & Emit_Field_Addr (Ctx, Dst_Ptr, 8)
                    & ", " & Emit_Field_Addr (Ctx, Src_Base, 8)
                    & ", " & Img (Copy_End - 8) & ", align 1");
               end if;
            end Emit_Tagged_Record_Memmove;

            -- Deep-copy discriminant-dependent array component backing buffers so Dst & Src
            -- never alias (must run BEFORE Adjust so Adjust observes independent buffers!)
            procedure Emit_Deep_Copy_Disc_Arrays is
            begin
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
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
                                 if Found and then not Field_Is_Inline_Array (FE, CTI) then
                                    declare
                                       Comp_TI : constant Type_Info := Get_Type_Info (Ctx, C.Comp_Type);
                                       Elem_T  : Node_Id;
                                    begin
                                       if Node_Valid (Comp_TI.Elem_Type)
                                         and then Get_Node (Comp_TI.Elem_Type).Def_Kind = A_Subtype_Indication
                                       then
                                          Elem_T := Comp_TI.Elem_Type;
                                       else
                                          Elem_T := Array_Component_Type (C.Comp_Type);
                                       end if;
                                       declare
                                          FP_D     : constant String    := Emit_Field_Addr (Ctx, Dst_Ptr, FE.Byte_Offset);
                                          Src_Arr  : Expr_Val;
                                          Elem_TI  : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
                                          Elem_Sz  : constant Natural   := Elem_Storage_Size (Elem_TI);
                                          Elem_Al  : constant Positive  := Safe_Align (Elem_Storage_Align (Elem_TI));
                                          Tot_E    : Unbounded_String;
                                          Tot_B    : Unbounded_String;
                                          Alloc_Sz : constant String    := Next_Reg (Ctx.E, "dcasz");
                                          New_Buf  : Unbounded_String;
                                       begin
                                          A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, FP_D, C.Comp_Type, Src_Arr);
                                          A95_CG_Expr.Arrays.Emit_Array_Byte_Size
                                            (Ctx, Src_Arr.First_Regs, Src_Arr.Last_Regs, Src_Arr.NDims, Elem_Sz, Tot_E, Tot_B);
                                          Emit_Inst (Ctx.E, Alloc_Sz & " = max_s.i64 " & To_String (Tot_B) & ", 1");
                                          Emit_Call_Or_Invoke (Ctx, "@__ada_alloc_aligned", Alloc_Sz & ", " & Img (Elem_Al), "ptr", New_Buf);
                                          Emit_Guarded_Memmove (Ctx, To_String (New_Buf), To_String (Src_Arr.Reg), To_String (Tot_B), Elem_Al);
                                          A95_CG_Expr.Arrays.Emit_Store_Arr_Desc
                                            (Ctx, FP_D, To_String (New_Buf), Src_Arr.First_Regs, Src_Arr.Last_Regs, Src_Arr.NDims);
                                       end;
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end Emit_Deep_Copy_Disc_Arrays;
         begin
            if Node_Valid (Src.Ada_Type) then
               Src_T := Src.Ada_Type;
            end if;
            Collect_Record_Components (Ctx, Dst_Type, Comps);

            -- Detect RM 13.6 change of representation between derived untagged record types
            if not Is_Tag and then Base_Type_Decl (Dst_Type) /= Base_Type_Decl (Src_T) then
               declare
                  Src_TI : constant Type_Info := Get_Type_Info (Ctx, Src_T);
               begin
                  if Src_TI.Byte_Size /= Dst_TI.Byte_Size then
                     Diff_Rep := True;
                  else
                     for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                        declare
                           C        : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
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
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if C.Is_Disc then
                        declare
                           DF, SF   : Boolean;
                           DFE, SFE : Field_Entry;
                           Src_Lk_T : Node_Id := Dst_Type;
                        begin
                           if Diff_Rep then
                              Src_Lk_T := Src_T;
                           end if;
                           Lookup_Field (Ctx, Dst_Type, C.Def_Node, DF, DFE);
                           Lookup_Field (Ctx, Src_Lk_T, C.Def_Node, SF, SFE);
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
                  end;
               end loop;
            end if;

            if Diff_Rep then
               -- RM 13.6: Component-by-component change-of-representation copy
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if not C.In_Variant then
                        Emit_Copy_Single_Comp_Rep (C);
                     end if;
                  end;
               end loop;
               Walk_Copy_Vars (Ctx, Dst_Type, Src_P, Src_T, Comps, "crv");
               Emit_Deep_Copy_Disc_Arrays;
            elsif Is_Assign and then Has_Ctrl then
               declare
                  Not_Self  : constant String := Next_Reg (Ctx.E, "rnself");
                  NonSelf_L : constant String := Next_Label (Ctx.E, "rc_cpy");
                  Self_L    : constant String := Next_Label (Ctx.E, "rc_slf");
                  Unw_L     : constant String := Next_Label (Ctx.E, "rc_unw");
                  S_Unw_L   : constant String := Next_Label (Ctx.E, "rc_suw");
                  Done_L    : constant String := Next_Label (Ctx.E, "rc_dn");
                  Exn_R     : constant String := Next_Reg (Ctx.E, "rcex");
                  Exn_S     : constant String := Next_Reg (Ctx.E, "rces");
                  SS_Mark   : Unbounded_String;
                  Tmp_P     : Unbounded_String;
               begin
                  Emit_Inst (Ctx.E, Not_Self & " = cmp_ne.ptr " & Dst_Ptr & ", " & Src_P);
                  Emit_Term (Ctx.E, "br " & Not_Self & ", " & NonSelf_L & ", " & Self_L);

                  Emit_Label (Ctx.E, NonSelf_L);
                  -- RM 9.8(11): Controlled assignment is abort-deferred
                  Emit_Abort_Defer (Ctx);
                  Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
                      Current_Exn   => Null_Unbounded_String,
                      In_Handler    => False,
                      Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
                  Emit_Deep_Finalize (Ctx, Dst_Ptr, Dst_Type);
                  if Sz > 0 then
                     if Is_Tag then
                        Emit_Tagged_Record_Memmove (Src_P);
                     else
                        Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", " & Img (Sz) & ", align " & Img (Al));
                     end if;
                  end if;
                  Emit_Deep_Copy_Disc_Arrays;
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  Handler_Vecs.Delete_Last (Ctx.Handlers);
                  if not Is_Terminated (Ctx.E) then
                     Emit_Abort_Undefer (Ctx);
                     Emit_Term (Ctx.E, "jmp " & Done_L);
                  end if;

                  -- RM 7.6(17), 5.2(12-16): Controlled self-assignment X := X must snapshot
                  -- X into a temporary before Finalize, then copy back and Adjust!
                  Emit_Label (Ctx.E, Self_L);
                  Emit_Abort_Defer (Ctx);
                  if Sz > 0 then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_mark", "", "ptr", SS_Mark, Nounwind => True);
                     Emit_Call_Or_Invoke
                       (Ctx, "@__ada_ss_alloc", Img (Sz) & ", " & Img (Al), "ptr", Tmp_P, Nounwind => True);
                     Emit_Inst (Ctx.E, "memmove " & To_String (Tmp_P) & ", " & Dst_Ptr & ", " & Img (Sz) & ", align " & Img (Al));
                  end if;
                  Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (S_Unw_L),
                      Current_Exn   => Null_Unbounded_String,
                      In_Handler    => False,
                      Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
                  Emit_Deep_Finalize (Ctx, Dst_Ptr, Dst_Type);
                  if Sz > 0 then
                     if Is_Tag then
                        Emit_Tagged_Record_Memmove (To_String (Tmp_P));
                     else
                        Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & To_String (Tmp_P) & ", " & Img (Sz) & ", align " & Img (Al));
                     end if;
                  end if;
                  Emit_Deep_Copy_Disc_Arrays;
                  Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type);
                  Handler_Vecs.Delete_Last (Ctx.Handlers);
                  if not Is_Terminated (Ctx.E) then
                     if Sz > 0 then
                        Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mark), Nounwind => True);
                     end if;
                     Emit_Abort_Undefer (Ctx);
                     Emit_Term (Ctx.E, "jmp " & Done_L);
                  end if;

                  Emit_Label (Ctx.E, S_Unw_L, Exn_S & ": ptr");
                  if Sz > 0 then
                     Emit_Call_Or_Invoke (Ctx, "@__ada_ss_release", To_String (SS_Mark), Nounwind => True);
                  end if;
                  Emit_Abort_Undefer (Ctx);
                  Emit_Raise_Occurrence (Ctx, Exn_S);

                  Emit_Label (Ctx.E, Unw_L, Exn_R & ": ptr");
                  Emit_Abort_Undefer (Ctx);
                  Emit_Raise_Occurrence (Ctx, Exn_R);

                  Emit_Label (Ctx.E, Done_L);
               end;
            else
               -- Plain copy or initialization copy
               if Sz > 0 then
                  if Is_Tag and then Is_Assign then
                     Emit_Tagged_Record_Memmove (Src_P);
                  else
                     Emit_Inst (Ctx.E, "memmove " & Dst_Ptr & ", " & Src_P & ", " & Img (Sz) & ", align " & Img (Al));
                  end if;
               end if;
               Emit_Deep_Copy_Disc_Arrays;

               if Has_Ctrl then
                  if Eff_Skip_Adjust then
                     if Register_Fin and then not (not Skip_Adjust and then Is_Arr_Temp_Dst) then
                        Emit_Register_Finalizer (Ctx, Dst_Ptr, Dst_Type);
                     end if;
                  else
                     Emit_Deep_Adjust (Ctx, Dst_Ptr, Dst_Type, Register_Fin => Register_Fin);
                  end if;
               end if;
            end if;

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
   end Emit_Copy_Composite_Impl;

   procedure Emit_Copy_Composite
     (Ctx             : Context;
      Dst_Ptr         : String;
      Src             : Expr_Val;
      Dst_Type        : Node_Id;
      Is_Assign       : Boolean := False;
      Register_Fin    : Boolean := True;
      Dst_Constrained : Boolean := False)
   is
   begin
      Emit_Copy_Composite_Impl
        (Ctx             => Ctx,
         Dst_Ptr         => Dst_Ptr,
         Src             => Src,
         Dst_Type        => Dst_Type,
         Is_Assign       => Is_Assign,
         Register_Fin    => Register_Fin,
         Dst_Constrained => Dst_Constrained,
         Skip_Adjust     => False);
   end Emit_Copy_Composite;

   -- =========================================================================
   -- Controlled Type Lifecycle Hooks (RM 7.6 & 7.6.1 Deep Lifecycle)
   -- =========================================================================

   procedure Emit_Controlled_Init
     (Ctx           : Context;
      Obj_Ptr       : String;
      Obj_Type      : Node_Id;
      Register_Fin  : Boolean := False;
      Register_Deep : Boolean := False)
   is
      Unw_L : constant String := Next_Label (Ctx.E, "cini_u");
      Dn_L  : constant String := Next_Label (Ctx.E, "cini_d");
      Exn_R : constant String := Next_Reg (Ctx.E, "cini_e");
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      if not Is_Controlled_Type (Ctx.Sem, Obj_Type) and then not Get_Type_Info (Ctx, Obj_Type).Is_Controlled then
         return;
      end if;
      -- RM 9.8(5): Execution of Initialize during default initialization is abort-deferred
      Emit_Abort_Defer (Ctx);
      Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
          Current_Exn   => Null_Unbounded_String,
          In_Handler    => False,
          Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
      Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "initialize");
      Handler_Vecs.Delete_Last (Ctx.Handlers);
      if not Is_Terminated (Ctx.E) then
         if Register_Deep then
            Emit_Register_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         elsif Register_Fin then
            Emit_Register_Single_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         end if;
         Emit_Abort_Undefer (Ctx);
         Emit_Term (Ctx.E, "jmp " & Dn_L);
      end if;
      Emit_Label (Ctx.E, Unw_L, Exn_R & ": ptr");
      Emit_Abort_Undefer (Ctx);
      Emit_Raise_Occurrence (Ctx, Exn_R);
      Emit_Label (Ctx.E, Dn_L);
   end Emit_Controlled_Init;

   procedure Emit_Controlled_Adjust
     (Ctx      : Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
   begin
      Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, "adjust");
   end Emit_Controlled_Adjust;

   -- RM 7.6.1(14)/(16): Invoke a single Adjust or Finalize operation inside a local unwind
   -- handler so any exception raised records Failed_Slot := 1 without aborting remaining parts.
   procedure Emit_Controlled_Call_Protected
     (Ctx          : Context;
      Obj_Ptr      : String;
      Obj_Type     : Node_Id;
      Prim_Name    : String;
      Failed_Slot  : String;
      Register_Fin : Boolean := False)
   is
      Unw_L : constant String := Next_Label (Ctx.E, "ctr_u");
      Cnt_L : constant String := Next_Label (Ctx.E, "ctr_c");
      Exn_R : constant String := Next_Reg (Ctx.E, "ctrex");
   begin
      Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (Unw_L),
          Current_Exn   => Null_Unbounded_String,
          In_Handler    => False,
          Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
      Emit_Controlled_Call (Ctx, Obj_Ptr, Obj_Type, Prim_Name);
      Handler_Vecs.Delete_Last (Ctx.Handlers);
      if not Is_Terminated (Ctx.E) then
         if Register_Fin then
            -- RM 7.6.1(16/1): Register finalizer only for parts whose Adjust completed normally
            Emit_Register_Single_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         end if;
         Emit_Term (Ctx.E, "jmp " & Cnt_L);
      end if;
      Emit_Label (Ctx.E, Unw_L & "(" & Exn_R & ": ptr)");
      Emit_Inst (Ctx.E, "store.i8 1, " & Failed_Slot & ", align 1");
      Emit_Term (Ctx.E, "jmp " & Cnt_L);
      Emit_Label (Ctx.E, Cnt_L);
   end Emit_Controlled_Call_Protected;

   procedure Emit_Deep_Adjust_Impl
     (Ctx          : Context;
      Obj_Ptr      : String;
      Obj_Type     : Node_Id;
      Failed_Slot  : String;
      Register_Fin : Boolean := False);
   procedure Emit_Deep_Finalize_Impl
     (Ctx         : Context;
      Obj_Ptr     : String;
      Obj_Type    : Node_Id;
      Failed_Slot : String);

   -- Unified controlled array element walker (forward for Adjust / Register_Fin,
   -- reverse for Finalize).
   generic
      with procedure On_Elem (Elem_Ptr : String; Elem_Type : Node_Id);
   procedure Emit_Controlled_Array_Walk
     (Ctx           : Context;
      Obj_Ptr       : String;
      Obj_Type      : Node_Id;
      TI            : Type_Info;
      Lbl_Prefix    : String;
      Reverse_Order : Boolean := False);

   procedure Emit_Controlled_Array_Walk
     (Ctx           : Context;
      Obj_Ptr       : String;
      Obj_Type      : Node_Id;
      TI            : Type_Info;
      Lbl_Prefix    : String;
      Reverse_Order : Boolean := False)
   is
      Elem_T  : constant Node_Id   := Array_Component_Type (Obj_Type);
      Elem_TI : constant Type_Info := Get_Type_Info (Ctx, Elem_T);
   begin
      if not Type_Has_Controlled_Parts (Ctx, Elem_T) then
         return;
      end if;
      declare
         ND       : Positive          := 1;
         Data_Ptr : Unbounded_String  := To_Unbounded_String (Obj_Ptr);
         Firsts   : Str_Array;
         Lasts    : Str_Array;
         Tot_E    : Unbounded_String;
         Tot_B    : Unbounded_String;
         IV_Slot  : constant String := Next_Reg (Ctx.E, Lbl_Prefix & "_i");
         Hdr_L    : constant String := Next_Label (Ctx.E, Lbl_Prefix & "_h");
         Bdy_L    : constant String := Next_Label (Ctx.E, Lbl_Prefix & "_b");
         End_L    : constant String := Next_Label (Ctx.E, Lbl_Prefix & "_e");
         Cur_I    : constant String := Next_Reg (Ctx.E, Lbl_Prefix & "i");
         Cond     : constant String := Next_Reg (Ctx.E, Lbl_Prefix & "c");
         Nxt_I    : constant String := Next_Reg (Ctx.E, Lbl_Prefix & "ni");
      begin
         if TI.NDims > 0 then
            ND := TI.NDims;
         end if;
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
         Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
         if Reverse_Order then
            declare
               Init_I : constant String := Next_Reg (Ctx.E, Lbl_Prefix & "0");
            begin
               Emit_Inst (Ctx.E, Init_I & " = sub.i64 " & To_String (Tot_E) & ", 1");
               Emit_Inst (Ctx.E, "store.i64 " & Init_I & ", " & IV_Slot & ", align 8");
            end;
         else
            Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
         end if;
         Emit_Term (Ctx.E, "jmp " & Hdr_L);

         Emit_Label (Ctx.E, Hdr_L);
         Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
         if Reverse_Order then
            Emit_Inst (Ctx.E, Cond & " = cmp_ge_s.i64 " & Cur_I & ", 0");
         else
            Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
         end if;
         Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);

         Emit_Label (Ctx.E, Bdy_L);
         On_Elem (Emit_Elem_Ptr (Ctx, Elem_TI, To_String (Data_Ptr), Cur_I), Elem_T);
         if Reverse_Order then
            Emit_Inst (Ctx.E, Nxt_I & " = sub.i64 " & Cur_I & ", 1");
         else
            Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
         end if;
         Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
         Emit_Term (Ctx.E, "jmp " & Hdr_L);

         Emit_Label (Ctx.E, End_L);
      end;
   end Emit_Controlled_Array_Walk;

   -- Class-wide controlled dispatch via @AdaTagRec slot 12 (deep_adjust) / 13 (deep_finalize).
   -- Handles concrete extensions with controlled components even when the static root is
   -- not controlled; falls back to root vtable dispatch when the concrete type is local/nested.
   procedure Emit_Class_Wide_Ctrl_Thunk_Call
     (Ctx          : Context;
      Obj_Ptr      : String;
      Obj_Type     : Node_Id;
      Slot_Num     : Natural;
      Prim_Name    : String;
      Failed_Slot  : String;
      Register_Fin : Boolean := False)
   is
      Tag_R      : constant String := Next_Reg (Ctx.E, "cwctag");
      Tag_Ok     : constant String := Next_Reg (Ctx.E, "cwctok");
      Slot_P     : constant String := Next_Reg (Ctx.E, "cwcslp");
      Fn_P       : constant String := Next_Reg (Ctx.E, "cwcfnp");
      Fn_Ok      : constant String := Next_Reg (Ctx.E, "cwcfok");
      L_Slot     : constant String := Next_Label (Ctx.E, "cwc_sl");
      L_Thunk    : constant String := Next_Label (Ctx.E, "cwc_tk");
      L_Unw      : constant String := Next_Label (Ctx.E, "cwc_uw");
      L_Fallback : constant String := Next_Label (Ctx.E, "cwc_fb");
      L_Done     : constant String := Next_Label (Ctx.E, "cwc_dn");
      Exn_R      : constant String := Next_Reg (Ctx.E, "cwcex");
      Dummy      : Unbounded_String;
      Root_Ctrl  : constant Boolean :=
        Is_Controlled_Type (Ctx.Sem, Obj_Type) or else Get_Type_Info (Ctx, Obj_Type).Is_Controlled;
   begin
      Add_Sig_Decl (Ctx.E, "@__ada_ctrl_sig", "sig @__ada_ctrl_sig = (ptr) -> void cc ""c""");
      Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & Obj_Ptr & ", align 8");
      Emit_Inst (Ctx.E, Tag_Ok & " = cmp_ne.ptr " & Tag_R & ", 0");
      Emit_Term (Ctx.E, "br " & Tag_Ok & ", " & L_Slot & ", " & L_Done);

      Emit_Label (Ctx.E, L_Slot);
      Emit_Inst (Ctx.E, Slot_P & " = field_ptr @AdaTagRec, " & Tag_R & ", " & Img (Slot_Num));
      Emit_Inst (Ctx.E, Fn_P & " = load.ptr " & Slot_P & ", align 8");
      Emit_Inst (Ctx.E, Fn_Ok & " = cmp_ne.ptr " & Fn_P & ", 0");
      Emit_Term (Ctx.E, "br " & Fn_Ok & ", " & L_Thunk & ", " & L_Fallback);

      Emit_Label (Ctx.E, L_Thunk);
      Handler_Vecs.Append (Ctx.Handlers, (Handler_Label => To_Unbounded_String (L_Unw),
          Current_Exn   => Null_Unbounded_String,
          In_Handler    => False,
          Cleanup_Depth => Natural (Cleanup_Vecs.Length (Ctx.Cleanups))));
      Emit_Indirect_Call_Or_Invoke (Ctx, "@__ada_ctrl_sig", Fn_P, Obj_Ptr, "void", Dummy);
      Handler_Vecs.Delete_Last (Ctx.Handlers);
      if not Is_Terminated (Ctx.E) then
         if Register_Fin then
            Emit_Register_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         end if;
         Emit_Term (Ctx.E, "jmp " & L_Done);
      end if;

      Emit_Label (Ctx.E, L_Unw, Exn_R & ": ptr");
      Emit_Inst (Ctx.E, "store.i8 1, " & Failed_Slot & ", align 1");
      Emit_Term (Ctx.E, "jmp " & L_Done);

      Emit_Label (Ctx.E, L_Fallback);
      if Root_Ctrl then
         Emit_Controlled_Call_Protected
           (Ctx, Obj_Ptr, Obj_Type, Prim_Name, Failed_Slot, Register_Fin => Register_Fin);
      elsif Register_Fin then
         -- Limited controlled extension of a non-controlled root (slot 12 is null, slot 13 non-null)
         Emit_Register_Finalizer (Ctx, Obj_Ptr, Obj_Type);
      end if;
      Emit_Term (Ctx.E, "jmp " & L_Done);

      Emit_Label (Ctx.E, L_Done);
   end Emit_Class_Wide_Ctrl_Thunk_Call;

   procedure Emit_Register_Class_Wide_Finalizer
     (Ctx        : Context;
      Obj_Ptr    : String;
      Obj_Type   : Node_Id;
      Scope_Mark : String := "")
   is
      Scope_Arg_U : Unbounded_String := To_Unbounded_String ("0");
      Tag_R      : constant String := Next_Reg (Ctx.E, "cwftag");
      Tag_Ok     : constant String := Next_Reg (Ctx.E, "cwftok");
      Slot_P     : constant String := Next_Reg (Ctx.E, "cwfslp");
      Fn_P       : constant String := Next_Reg (Ctx.E, "cwffnp");
      Fn_Ok      : constant String := Next_Reg (Ctx.E, "cwffok");
      L_Slot     : constant String := Next_Label (Ctx.E, "cwf_sl");
      L_Reg      : constant String := Next_Label (Ctx.E, "cwf_rg");
      L_Fallback : constant String := Next_Label (Ctx.E, "cwf_fb");
      L_Done     : constant String := Next_Label (Ctx.E, "cwf_dn");
      Root_Ctrl  : constant Boolean :=
        Is_Controlled_Type (Ctx.Sem, Obj_Type) or else Get_Type_Info (Ctx, Obj_Type).Is_Controlled;
   begin
      if Scope_Mark'Length > 0 then
         Scope_Arg_U := To_Unbounded_String (Scope_Mark);
      elsif Length (Ctx.Cur_Fin_Reg) > 0 then
         Scope_Arg_U := Ctx.Cur_Fin_Reg;
      end if;
      Emit_Inst (Ctx.E, Tag_R & " = load.ptr " & Obj_Ptr & ", align 8");
      Emit_Inst (Ctx.E, Tag_Ok & " = cmp_ne.ptr " & Tag_R & ", 0");
      Emit_Term (Ctx.E, "br " & Tag_Ok & ", " & L_Slot & ", " & L_Done);

      Emit_Label (Ctx.E, L_Slot);
      Emit_Inst (Ctx.E, Slot_P & " = field_ptr @AdaTagRec, " & Tag_R & ", 13");
      Emit_Inst (Ctx.E, Fn_P & " = load.ptr " & Slot_P & ", align 8");
      Emit_Inst (Ctx.E, Fn_Ok & " = cmp_ne.ptr " & Fn_P & ", 0");
      Emit_Term (Ctx.E, "br " & Fn_Ok & ", " & L_Reg & ", " & L_Fallback);

      Emit_Label (Ctx.E, L_Reg);
      Emit_Call_Or_Invoke
        (Ctx, "@__ada_fin_register", To_String (Scope_Arg_U) & ", " & Obj_Ptr & ", " & Fn_P, Nounwind => True);
      Emit_Term (Ctx.E, "jmp " & L_Done);

      Emit_Label (Ctx.E, L_Fallback);
      if Root_Ctrl then
         Emit_Register_Single_Finalizer (Ctx, Obj_Ptr, Obj_Type, Scope_Mark => Scope_Mark);
      end if;
      Emit_Term (Ctx.E, "jmp " & L_Done);

      Emit_Label (Ctx.E, L_Done);
   end Emit_Register_Class_Wide_Finalizer;

   procedure Emit_Deep_Adjust_Impl
     (Ctx          : Context;
      Obj_Ptr      : String;
      Obj_Type     : Node_Id;
      Failed_Slot  : String;
      Register_Fin : Boolean := False)
   is
      TI : Type_Info;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      TI := Get_Type_Info (Ctx, Obj_Type);

      if TI.Kind = TK_Class_Wide or else Is_Class_Wide (Obj_Type) then
         Emit_Class_Wide_Ctrl_Thunk_Call
           (Ctx, Obj_Ptr, Obj_Type, 12, "adjust", Failed_Slot, Register_Fin => Register_Fin);
         return;
      end if;

      if not Type_Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;

      if TI.Kind = TK_Record or else Is_Record (Obj_Type) then
         -- RM 7.6(15): Adjust inner components BEFORE outer controlled record!
         declare
            Comps        : Comp_Vecs.Vector;
            Has_Ctrl_Var : constant Boolean := Record_Has_Controlled_Variant (Ctx, Obj_Type);
            Child_Reg    : constant Boolean := Register_Fin and then not Has_Ctrl_Var;

            procedure On_Adj_Var_Comp (C : Comp_Entry) is
               Found : Boolean;
               FE    : Field_Entry;
            begin
               if Type_Has_Controlled_Parts (Ctx, C.Comp_Type) then
                  Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                  if Found then
                     Emit_Deep_Adjust_Impl
                       (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset),
                        C.Comp_Type, Failed_Slot, Register_Fin => False);
                  end if;
               end if;
            end On_Adj_Var_Comp;

            procedure Walk_Adj_Vars is new Walk_Record_Variants (On_Adj_Var_Comp);
         begin
            Collect_Record_Components (Ctx, Obj_Type, Comps);
            for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
               begin
                  if not C.In_Variant and then Type_Has_Controlled_Parts (Ctx, C.Comp_Type) then
                     declare
                        Found : Boolean;
                        FE    : Field_Entry;
                     begin
                        Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                        if Found then
                           Emit_Deep_Adjust_Impl
                             (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset),
                              C.Comp_Type, Failed_Slot, Register_Fin => Child_Reg);
                        end if;
                     end;
                  end if;
               end;
            end loop;
            if Has_Ctrl_Var then
               Walk_Adj_Vars (Ctx, Obj_Type, Obj_Ptr, Obj_Type, Comps, "cv", Reverse_Order => False);
            end if;
            if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem, Obj_Type) then
               Emit_Controlled_Call_Protected
                 (Ctx, Obj_Ptr, Obj_Type, "adjust", Failed_Slot, Register_Fin => Child_Reg);
            end if;
            if Has_Ctrl_Var and then Register_Fin then
               declare
                  FV    : constant String := Next_Reg (Ctx.E, "avfv");
                  Ok_B  : constant String := Next_Reg (Ctx.E, "avok");
                  L_Reg : constant String := Next_Label (Ctx.E, "av_reg");
                  L_Skp : constant String := Next_Label (Ctx.E, "av_skp");
               begin
                  Emit_Inst (Ctx.E, FV & " = load.i8 " & Failed_Slot & ", align 1");
                  Emit_Inst (Ctx.E, Ok_B & " = cmp_eq.i8 " & FV & ", 0");
                  Emit_Term (Ctx.E, "br " & Ok_B & ", " & L_Reg & ", " & L_Skp);
                  Emit_Label (Ctx.E, L_Reg);
                  Emit_Register_Finalizer (Ctx, Obj_Ptr, Obj_Type);
                  Emit_Term (Ctx.E, "jmp " & L_Skp);
                  Emit_Label (Ctx.E, L_Skp);
               end;
            end if;
         end;
         return;
      end if;

      if (TI.Kind = TK_Constrained_Array or else TI.Kind = TK_Unconstrained_Array) then
         declare
            procedure On_Adj_Elem (Elem_Ptr : String; Elem_Type : Node_Id) is
            begin
               Emit_Deep_Adjust_Impl (Ctx, Elem_Ptr, Elem_Type, Failed_Slot, Register_Fin => Register_Fin);
            end On_Adj_Elem;

            procedure Walk_Arr is new Emit_Controlled_Array_Walk (On_Adj_Elem);
         begin
            Walk_Arr (Ctx, Obj_Ptr, Obj_Type, TI, "adj", Reverse_Order => False);
         end;
      end if;
   end Emit_Deep_Adjust_Impl;

   procedure Emit_Deep_Adjust
     (Ctx          : Context;
      Obj_Ptr      : String;
      Obj_Type     : Node_Id;
      Register_Fin : Boolean := False)
   is
      Is_CW : Boolean;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      Is_CW := Is_Class_Wide (Obj_Type) or else Get_Type_Info (Ctx, Obj_Type).Kind = TK_Class_Wide;
      if not Is_CW and then not Type_Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;
      declare
         Fail_S : constant String := Next_Reg (Ctx.E, "adjf");
         Fail_V : constant String := Next_Reg (Ctx.E, "adjfv");
         Is_F   : constant String := Next_Reg (Ctx.E, "adjfb");
      begin
         Emit_Entry_Alloca (Ctx.E, Fail_S & " = alloca i8, align 1");
         Emit_Inst (Ctx.E, "store.i8 0, " & Fail_S & ", align 1");
         Emit_Abort_Defer (Ctx);
         Emit_Deep_Adjust_Impl (Ctx, Obj_Ptr, Obj_Type, Fail_S, Register_Fin => Register_Fin);
         Emit_Abort_Undefer (Ctx);
         Emit_Inst (Ctx.E, Fail_V & " = load.i8 " & Fail_S & ", align 1");
         Emit_Inst (Ctx.E, Is_F & " = cmp_ne.i8 " & Fail_V & ", 0");
         Emit_Check_Fail_If (Ctx, Is_F, Program_Error_Tag (Ctx));
      end;
   end Emit_Deep_Adjust;

   procedure Emit_Deep_Finalize_Impl
     (Ctx         : Context;
      Obj_Ptr     : String;
      Obj_Type    : Node_Id;
      Failed_Slot : String)
   is
      TI : Type_Info;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      TI := Get_Type_Info (Ctx, Obj_Type);

      if TI.Kind = TK_Class_Wide or else Is_Class_Wide (Obj_Type) then
         Emit_Class_Wide_Ctrl_Thunk_Call (Ctx, Obj_Ptr, Obj_Type, 13, "finalize", Failed_Slot);
         return;
      end if;

      if not Type_Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;

      if TI.Kind = TK_Protected or else Is_Protected_Type (Obj_Type) then
         -- RM 9.4(20.1): Finalizing a protected object cancels queued entry calls
         -- (raising Program_Error in callers) and finalizes any controlled components!
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Emit_Call_Or_Invoke (Ctx, "@__ada_prot_fin_obj", Obj_Ptr, Nounwind => True);
            Collect_Record_Components (Ctx, Obj_Type, Comps);
            for K in reverse 1 .. Natural (Comp_Vecs.Length (Comps)) loop
               declare
                  C : constant Comp_Entry := Comp_Vecs.Element (Comps, K);
               begin
                  if not C.Is_Disc and then not C.In_Variant and then Type_Has_Controlled_Parts (Ctx, C.Comp_Type) then
                     declare
                        Found : Boolean;
                        FE    : Field_Entry;
                     begin
                        Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                        if Found then
                           Emit_Deep_Finalize_Impl (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type, Failed_Slot);
                        end if;
                     end;
                  end if;
               end;
            end loop;
         end;
         return;
      end if;

      if TI.Kind = TK_Record or else Is_Record (Obj_Type) then
         -- RM 7.6.1(9): Finalize outer controlled record BEFORE inner controlled components!
         if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem, Obj_Type) then
            Emit_Controlled_Call_Protected (Ctx, Obj_Ptr, Obj_Type, "finalize", Failed_Slot);
         end if;
         declare
            Comps : Comp_Vecs.Vector;

            procedure On_Fin_Var_Comp (C : Comp_Entry) is
               Found : Boolean;
               FE    : Field_Entry;
            begin
               if Type_Has_Controlled_Parts (Ctx, C.Comp_Type) then
                  Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                  if Found then
                     Emit_Deep_Finalize_Impl
                       (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type, Failed_Slot);
                  end if;
               end if;
            end On_Fin_Var_Comp;

            procedure Walk_Fin_Vars is new Walk_Record_Variants (On_Fin_Var_Comp);
         begin
            Collect_Record_Components (Ctx, Obj_Type, Comps);
            if Record_Has_Controlled_Variant (Ctx, Obj_Type) then
               Walk_Fin_Vars (Ctx, Obj_Type, Obj_Ptr, Obj_Type, Comps, "cv", Reverse_Order => True);
            end if;
            -- RM 7.6.1(9): Finalize components with per-object access discriminant constraints
            -- FIRST (in reverse declaration order), then all other components in reverse order!
            for Want_Acc_Disc in reverse Boolean loop
               for K in reverse 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, K);
                  begin
                     if not C.In_Variant
                       and then Type_Has_Controlled_Parts (Ctx, C.Comp_Type)
                       and then Comp_Has_Per_Object_Acc_Disc (C) = Want_Acc_Disc
                     then
                        declare
                           Found : Boolean;
                           FE    : Field_Entry;
                        begin
                           Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                           if Found then
                              Emit_Deep_Finalize_Impl
                                (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type, Failed_Slot);
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end loop;
         end;
         return;
      end if;

      if (TI.Kind = TK_Constrained_Array or else TI.Kind = TK_Unconstrained_Array) then
         declare
            procedure On_Fin_Elem (Elem_Ptr : String; Elem_Type : Node_Id) is
            begin
               Emit_Deep_Finalize_Impl (Ctx, Elem_Ptr, Elem_Type, Failed_Slot);
            end On_Fin_Elem;

            procedure Walk_Arr is new Emit_Controlled_Array_Walk (On_Fin_Elem);
         begin
            Walk_Arr (Ctx, Obj_Ptr, Obj_Type, TI, "dfin", Reverse_Order => True);
         end;
      end if;
   end Emit_Deep_Finalize_Impl;

   procedure Emit_Deep_Finalize
     (Ctx      : Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
      Is_CW : Boolean;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      Is_CW := Is_Class_Wide (Obj_Type) or else Get_Type_Info (Ctx, Obj_Type).Kind = TK_Class_Wide;
      if not Is_CW and then not Type_Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;
      declare
         Fail_S : constant String := Next_Reg (Ctx.E, "finf");
         Fail_V : constant String := Next_Reg (Ctx.E, "finfv");
         Is_F   : constant String := Next_Reg (Ctx.E, "finfb");
      begin
         Emit_Entry_Alloca (Ctx.E, Fail_S & " = alloca i8, align 1");
         Emit_Inst (Ctx.E, "store.i8 0, " & Fail_S & ", align 1");
         -- RM 9.8(5): Finalization of a controlled object is abort-deferred
         Emit_Abort_Defer (Ctx);
         Emit_Deep_Finalize_Impl (Ctx, Obj_Ptr, Obj_Type, Fail_S);
         Emit_Abort_Undefer (Ctx);
         Emit_Inst (Ctx.E, Fail_V & " = load.i8 " & Fail_S & ", align 1");
         Emit_Inst (Ctx.E, Is_F & " = cmp_ne.i8 " & Fail_V & ", 0");
         Emit_Check_Fail_If (Ctx, Is_F, Program_Error_Tag (Ctx));
      end;
   end Emit_Deep_Finalize;

   procedure Emit_Pending_Ctrl_Thunks (Ctx : Context) is
      Batch : Node_Vecs.Vector;
   begin
      while not Asis.Store.Node_Vecs.Is_Empty (Ctx.Pending_Ctrl_Thunks) loop
         Batch := Ctx.Pending_Ctrl_Thunks;
         Asis.Store.Node_Vecs.Clear (Ctx.Pending_Ctrl_Thunks);
         for BI in 1 .. Natural (Node_Vecs.Length (Batch)) loop
            declare
               Spec_T : constant Node_Id := Node_Vecs.Element (Batch, BI);
            begin
               if Node_Valid (Spec_T) and then not A95_CG_State.Node_Sets.Contains (Ctx.Emitted_Ctrl_Thunks, Spec_T) then
                  A95_CG_State.Node_Sets.Insert (Ctx.Emitted_Ctrl_Thunks, Spec_T);
                  if not Is_Limited (Spec_T) then
                     declare
                        Sym : constant String := Tag_Ctrl_Thunk_Sym (Ctx, Spec_T, "cadj");
                     begin
                        if not Has_Symbol (Ctx.E, Sym) then
                           declare
                              Saved_F : Func_Buffer;
                              Snap    : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
                           begin
                              Begin_Func (Ctx.E, Saved_F, "func " & Sym & "(%obj: ptr) -> void cc ""c""");
                              Reset_Subp_State (Ctx);
                              Emit_Deep_Adjust (Ctx, "%obj", Spec_T, Register_Fin => False);
                              if not Is_Terminated (Ctx.E) then
                                 Emit_Term (Ctx.E, "ret");
                              end if;
                              End_Func (Ctx.E, Saved_F);
                              Restore_Subp_State (Ctx, Snap);
                           end;
                        end if;
                     end;
                  end if;
                  declare
                     Sym : constant String := Tag_Ctrl_Thunk_Sym (Ctx, Spec_T, "cfin");
                  begin
                     if not Has_Symbol (Ctx.E, Sym) then
                        declare
                           Saved_F : Func_Buffer;
                           Snap    : constant Subp_State_Snapshot := Save_Subp_State (Ctx);
                        begin
                           Begin_Func (Ctx.E, Saved_F, "func " & Sym & "(%obj: ptr) -> void cc ""c""");
                           Reset_Subp_State (Ctx);
                           Emit_Deep_Finalize (Ctx, "%obj", Spec_T);
                           if not Is_Terminated (Ctx.E) then
                              Emit_Term (Ctx.E, "ret");
                           end if;
                           End_Func (Ctx.E, Saved_F);
                           Restore_Subp_State (Ctx, Snap);
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end loop;
   end Emit_Pending_Ctrl_Thunks;

   procedure Emit_Register_Single_Finalizer
     (Ctx        : Context;
      Obj_Ptr    : String;
      Obj_Type   : Node_Id;
      Scope_Mark : String := "")
   is
      Prim_Decl   : Node_Id;
      Slot_Idx    : Integer;
      Scope_Arg_U : Unbounded_String := To_Unbounded_String ("0");
   begin
      if Scope_Mark'Length > 0 then
         Scope_Arg_U := To_Unbounded_String (Scope_Mark);
      elsif Length (Ctx.Cur_Fin_Reg) > 0 then
         Scope_Arg_U := Ctx.Cur_Fin_Reg;
      end if;
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      if not Is_Controlled_Type (Ctx.Sem, Obj_Type) and then not Get_Type_Info (Ctx, Obj_Type).Is_Controlled then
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
            Emit_Call_Or_Invoke (Ctx, "@__ada_fin_register", To_String (Scope_Arg_U) & ", " & Obj_Ptr & ", " & Fn_P, Nounwind => True);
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
            Emit_Call_Or_Invoke (Ctx, "@__ada_fin_register", To_String (Scope_Arg_U) & ", " & Obj_Ptr & ", " & Fn_R, Nounwind => True);
         end;
      end if;
   end Emit_Register_Single_Finalizer;

   function Ensure_Deep_Finalizer_Thunk (Ctx : Context; Obj_Type : Node_Id) return String is
      Mng   : constant String := Mangle_Name (Ctx, Obj_Type, "dfin");
      Sym_U : Unbounded_String;
   begin
      if Mng'Length > 0 and then Mng (Mng'First) = '@' then
         Sym_U := To_Unbounded_String (Mng);
      else
         Sym_U := To_Unbounded_String ("@" & Mng);
      end if;
      declare
         Sym : constant String := To_String (Sym_U);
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
      end;
   end Ensure_Deep_Finalizer_Thunk;

   procedure Register_Heap_Finalizer
     (Ctx      : Context;
      Acc_Type : Node_Id;
      Heap_Ptr : String;
      Obj_Type : Node_Id)
   is
      Coll_Mark : Unbounded_String;
      Acc_Base  : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Acc_Type));
      Is_CW     : Boolean;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      Is_CW := Is_Class_Wide (Obj_Type) or else Get_Type_Info (Ctx, Obj_Type).Kind = TK_Class_Wide;
      if not Is_CW and then not Type_Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;
      if Node_Valid (Acc_Type) and then Node_Str_Maps.Contains (Ctx.Acc_Collections, Acc_Type) then
         Coll_Mark := Node_Str_Maps.Element (Ctx.Acc_Collections, Acc_Type);
      elsif Node_Valid (Acc_Base) and then Node_Str_Maps.Contains (Ctx.Acc_Collections, Acc_Base) then
         Coll_Mark := Node_Str_Maps.Element (Ctx.Acc_Collections, Acc_Base);
      else
         return;
      end if;

      if Is_CW then
         Emit_Register_Class_Wide_Finalizer (Ctx, Heap_Ptr, Obj_Type, Scope_Mark => To_String (Coll_Mark));
         return;
      end if;

      declare
         Thunk_Sym : constant String := Ensure_Deep_Finalizer_Thunk (Ctx, Obj_Type);
         Fn_R      : constant String := Next_Reg (Ctx.E, "hfin");
      begin
         Emit_Inst (Ctx.E, Fn_R & " = addr " & Thunk_Sym);
         Emit_Call_Or_Invoke
           (Ctx, "@__ada_fin_register",
            To_String (Coll_Mark) & ", " & Heap_Ptr & ", " & Fn_R,
            Nounwind => True);
      end;
   end Register_Heap_Finalizer;

   procedure Emit_Register_Finalizer
     (Ctx      : Context;
      Obj_Ptr  : String;
      Obj_Type : Node_Id)
   is
      TI : Type_Info;
   begin
      if not Node_Valid (Obj_Type) then
         return;
      end if;
      TI := Get_Type_Info (Ctx, Obj_Type);

      if TI.Kind = TK_Class_Wide or else Is_Class_Wide (Obj_Type) then
         Emit_Register_Class_Wide_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         return;
      end if;

      if not Type_Has_Controlled_Parts (Ctx, Obj_Type) then
         return;
      end if;

      if TI.Kind = TK_Record or else Is_Record (Obj_Type) then
         if Record_Has_Controlled_Variant (Ctx, Obj_Type) then
            -- RM 7.6.1(9): Register a per-type deep-finalize thunk so any discriminant
            -- mutation before scope exit finalizes the currently active variant!
            declare
               U_Rec       : constant Node_Id  := Unwrap_Record_Decl (Obj_Type);
               Base_T      : Node_Id           := Obj_Type;
               Scope_Arg_U : Unbounded_String  := To_Unbounded_String ("0");
            begin
               if Node_Valid (U_Rec) then
                  Base_T := U_Rec;
               end if;
               if Length (Ctx.Cur_Fin_Reg) > 0 then
                  Scope_Arg_U := Ctx.Cur_Fin_Reg;
               end if;
               declare
                  Thunk_Sym : constant String := Ensure_Deep_Finalizer_Thunk (Ctx, Base_T);
                  Fn_R      : constant String := Next_Reg (Ctx.E, "vfin");
               begin
                  Emit_Inst (Ctx.E, Fn_R & " = addr " & Thunk_Sym);
                  Emit_Call_Or_Invoke
                    (Ctx, "@__ada_fin_register",
                     To_String (Scope_Arg_U) & ", " & Obj_Ptr & ", " & Fn_R,
                     Nounwind => True);
               end;
            end;
            return;
         end if;
         -- Register inner controlled components FIRST, outer controlled record LAST
         -- so LIFO @__ada_fin_leave finalizes outer BEFORE inner, and per-object
         -- access-discriminant components BEFORE non-constrained components (RM 7.6.1(9))!
         declare
            Comps : Comp_Vecs.Vector;
         begin
            Collect_Record_Components (Ctx, Obj_Type, Comps);
            for Want_Acc_Disc in Boolean loop
               for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
                  declare
                     C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
                  begin
                     if not C.In_Variant
                       and then Type_Has_Controlled_Parts (Ctx, C.Comp_Type)
                       and then Comp_Has_Per_Object_Acc_Disc (C) = Want_Acc_Disc
                     then
                        declare
                           Found : Boolean;
                           FE    : Field_Entry;
                        begin
                           Lookup_Field (Ctx, Obj_Type, C.Def_Node, Found, FE);
                           if Found then
                              Emit_Register_Finalizer
                                (Ctx, Emit_Field_Addr (Ctx, Obj_Ptr, FE.Byte_Offset), C.Comp_Type);
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end loop;
         end;
         if TI.Is_Controlled or else Is_Controlled_Type (Ctx.Sem, Obj_Type) then
            Emit_Register_Single_Finalizer (Ctx, Obj_Ptr, Obj_Type);
         end if;
         return;
      end if;

      if (TI.Kind = TK_Constrained_Array or else TI.Kind = TK_Unconstrained_Array) then
         declare
            procedure On_Reg_Elem (Elem_Ptr : String; Elem_Type : Node_Id) is
            begin
               Emit_Register_Finalizer (Ctx, Elem_Ptr, Elem_Type);
            end On_Reg_Elem;

            procedure Walk_Arr is new Emit_Controlled_Array_Walk (On_Reg_Elem);
         begin
            Walk_Arr (Ctx, Obj_Ptr, Obj_Type, TI, "rfin", Reverse_Order => False);
         end;
      end if;
   end Emit_Register_Finalizer;

   -- =========================================================================
   -- Emit_Record_Equal (Structural Equality Skipping _tag)
   -- =========================================================================

   function Emit_Record_Equal
     (Ctx      : Context;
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
      function Emit_Nested_Array_Equal
        (AP1, AP2     : String;
         Arr_T        : Node_Id;
         Is_Inline    : Boolean := False;
         Inline_Bytes : Natural := 0) return String
      is
         ATI    : constant Type_Info := Get_Type_Info (Ctx, Arr_T);
         ND     : Positive           := 1;
         Elem_T : Node_Id;
      begin
         if ATI.NDims > 0 then
            ND := ATI.NDims;
         end if;
         if Node_Valid (ATI.Elem_Type)
           and then Get_Node (ATI.Elem_Type).Elem_Kind = A_Definition
           and then Get_Node (ATI.Elem_Type).Def_Kind = A_Subtype_Indication
           and then Node_Valid (Get_Node (ATI.Elem_Type).C2)
         then
            Elem_T := ATI.Elem_Type;
         else
            Elem_T := Array_Component_Type (Arr_T);
         end if;
         declare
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
            A_Data1  : Unbounded_String   := To_Unbounded_String (AP1);
            A_Data2  : Unbounded_String   := To_Unbounded_String (AP2);
         begin
         if Is_Inline then
            declare
               ESz : constant Positive := Positive'Max (1, Elem_Storage_Size (Elem_TI));
            begin
               Tot_E := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (Inline_Bytes / ESz), "i64", "nate"));
               Tot_B := To_Unbounded_String (Emit_Int_Const (Ctx, Integer_64 (Inline_Bytes), "i64", "natb"));
            end;
         elsif ATI.Kind = TK_Unconstrained_Array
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
            A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);
         else
            Dummy.Ada_Type := Arr_T;
            Dummy.NDims    := ND;
            for D in 1 .. ND loop
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, D, Firsts (D), Lasts (D));
            end loop;
            A95_CG_Expr.Arrays.Emit_Array_Byte_Size (Ctx, Firsts, Lasts, ND, Elem_Storage_Size (Elem_TI), Tot_E, Tot_B);
         end if;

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
            elsif (Elem_TI.Kind = TK_Record or else Elem_TI.Kind = TK_Class_Wide) then
               EqR := To_Unbounded_String (Emit_Record_Equal (Ctx, EP1, EP2, Elem_T));
            elsif (Elem_TI.Kind = TK_Constrained_Array or else Elem_TI.Kind = TK_Unconstrained_Array) then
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
         end;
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
                        SP : constant String := Elem_Storage_Pir_Type (Ctx, Comp_TI);
                        Al : Positive        := 1;
                        R1 : constant String := Next_Reg (Ctx.E, "fv1");
                        R2 : constant String := Next_Reg (Ctx.E, "fv2");
                     begin
                        if not FE.Has_Explicit_Offset then
                           Al := Safe_Align (Elem_Storage_Align (Comp_TI));
                        end if;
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

            elsif (Comp_TI.Kind = TK_Record or else Comp_TI.Kind = TK_Class_Wide) then
               Eq_R := To_Unbounded_String (Emit_Record_Equal (Ctx, FP1, FP2, Comp.Comp_Type));

            elsif (Comp_TI.Kind = TK_Constrained_Array or else Comp_TI.Kind = TK_Unconstrained_Array) then
               if Field_Is_Inline_Array (FE, Comp_TI) then
                  Eq_R := To_Unbounded_String
                    (Emit_Nested_Array_Equal (FP1, FP2, Comp.Comp_Type, Is_Inline => True, Inline_Bytes => FE.Field_Size));
               else
                  Eq_R := To_Unbounded_String (Emit_Nested_Array_Equal (FP1, FP2, Comp.Comp_Type));
               end if;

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

      procedure Walk_Cmp_Vars is new Walk_Record_Variants (Emit_Compare_Single_Comp);

      Out_R : constant String := Next_Reg (Ctx.E, "req");

      -- RM 4.5.2(14)/(24): Find an explicit user-defined primitive "=" declared for
      -- tagged type Spec_T itself (NOT predefined and NOT inherited from an ancestor).
      function Find_Own_Tagged_User_Eq (Spec_T : Node_Id) return Node_Id is
         U_Spec : constant Node_Id := Unwrap_Record_Decl (Spec_T);
         B_Spec : Node_Id          := Nil_Node_Id;

         function Scan_Prims (Owner : Node_Id) return Node_Id is
         begin
            if not Node_Valid (Owner) or else Ctx.Sem = null or else not Has_Sem (Owner) then
               return Nil_Node_Id;
            end if;
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem, Owner);
            begin
               for I in 1 .. Natural (Node_Vecs.Length (SI.Primitives)) loop
                  declare
                     P_Node : constant Node_Id := Node_Vecs.Element (SI.Primitives, I);
                     DN     : Node_Id;
                     PD     : Node_Id;
                  begin
                     if Get_Node (P_Node).Elem_Kind = A_Defining_Name then
                        DN := P_Node;
                     else
                        DN := First_Def_Name (P_Node);
                     end if;
                     if Get_Node (P_Node).Elem_Kind = A_Declaration then
                        PD := P_Node;
                     else
                        PD := Decl_Of_Def_Name (P_Node);
                     end if;
                     if Node_Valid (DN) and then Node_Valid (PD)
                       and then To_Lower (Name_Text (Get_Node (DN).Name)) = """="""
                     then
                        declare
                           PDR : constant Node_Rec := Get_Node (PD);
                        begin
                           if not PDR.Is_Predefined
                             and then not PDR.Is_Part_Of_Implicit
                             and then not PDR.Is_Part_Of_Inherited
                             and then Asis."/=" (PDR.Decl_Origin, Asis.An_Implicit_Predefined_Declaration)
                             and then (PDR.Decl_Kind = A_Function_Declaration or else PDR.Decl_Kind = A_Function_Body_Declaration or else PDR.Decl_Kind = A_Function_Renaming_Declaration or else PDR.Decl_Kind = A_Function_Instantiation)
                             and then PD /= Ctx.Cur_Subp_Node
                             and then (not Node_Valid (PDR.Sem_Body) or else PDR.Sem_Body /= Ctx.Cur_Subp_Node)
                           then
                              -- Verify both formal parameters have type U_Spec (2-arg equality on Spec_T)
                              declare
                                 P_Cnt : Natural := 0;
                                 Match : Boolean := True;
                              begin
                                 for PI in 1 .. List_Length (PDR.L2) loop
                                    declare
                                       PS     : constant Node_Id  := List_Item (PDR.L2, PI);
                                       PSR    : constant Node_Rec := Get_Node (PS);
                                       DN1    : Node_Id           := Nil_Node_Id;
                                       PT_Arg : Node_Id           := PS;
                                       PT     : Node_Id;
                                    begin
                                       if List_Length (PSR.L1) >= 1 then
                                          DN1 := List_Item (PSR.L1, 1);
                                       end if;
                                       if Node_Valid (DN1) then
                                          PT_Arg := DN1;
                                       end if;
                                       PT := Unwrap_Record_Decl (Resolve_Component_Type (PS, PT_Arg));
                                       P_Cnt := P_Cnt + List_Length (PSR.L1);
                                       if PT /= U_Spec then
                                          Match := False;
                                       end if;
                                    end;
                                 end loop;
                                 if Match and then P_Cnt = 2 then
                                    return PD;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end loop;
            end;
            return Nil_Node_Id;
         end Scan_Prims;

         Hit : Node_Id;
      begin
         if Node_Valid (Spec_T) then
            B_Spec := Base_Type_Decl (Spec_T);
         end if;
         Hit := Scan_Prims (U_Spec);
         if not Node_Valid (Hit) and then Node_Valid (B_Spec) and then B_Spec /= U_Spec then
            Hit := Scan_Prims (B_Spec);
         end if;
         if not Node_Valid (Hit) and then Node_Valid (Spec_T) and then Spec_T /= U_Spec and then Spec_T /= B_Spec then
            Hit := Scan_Prims (Spec_T);
         end if;
         return Hit;
      end Find_Own_Tagged_User_Eq;

      function Emit_Call_User_Eq (Eq_Decl : Node_Id) return String is
         SInfo : constant Subp_Info := Resolve_Or_Register_Subp (Ctx, Eq_Decl);
         Ret_R : Unbounded_String;
      begin
         Ensure_Extern_Subp (Ctx, SInfo);
         if SInfo.Needs_SL then
            declare
               SL_U : Unbounded_String := To_Unbounded_String ("null");
            begin
               if SInfo.Parent_Subp = Ctx.Cur_Subp_Node and then Length (Ctx.Cur_Frame_Reg) > 0 then
                  SL_U := Ctx.Cur_Frame_Reg;
               elsif Length (Ctx.Cur_SL_Reg) > 0 then
                  SL_U := Ctx.Cur_SL_Reg;
               end if;
               Emit_Call_Or_Invoke (Ctx, To_String (SInfo.Pir_Name), To_String (SL_U) & ", " & P1 & ", " & P2, "i8", Ret_R);
            end;
         else
            Emit_Call_Or_Invoke (Ctx, To_String (SInfo.Pir_Name), P1 & ", " & P2, "i8", Ret_R);
         end if;
         return To_String (Ret_R);
      end Emit_Call_User_Eq;

      Stop_Anc : Node_Id := Nil_Node_Id;
      Anc_Eq   : Node_Id := Nil_Node_Id;
   begin
      -- Builtin Unbounded_String / Unbounded_Wide_String equality (RM 4.5.2(24)):
      -- compare content bytes rather than heap buffer pointers!
      declare
         Is_US : Boolean := False;
         Is_W  : Boolean := False;
      begin
         Is_Unbounded_String_Type (Rec_Type, Is_US, Is_W);
         if Is_US then
            declare
               L1A   : constant String := Next_Reg (Ctx.E, "usl1a");
               L2A   : constant String  := Next_Reg (Ctx.E, "usl2a");
               L1    : constant String  := Next_Reg (Ctx.E, "usl1");
               L2    : constant String  := Next_Reg (Ctx.E, "usl2");
               Leq   : constant String  := Next_Reg (Ctx.E, "usleq");
               D1A   : constant String  := Next_Reg (Ctx.E, "usd1a");
               D2A   : constant String  := Next_Reg (Ctx.E, "usd2a");
               D1    : constant String  := Next_Reg (Ctx.E, "usd1");
               D2    : constant String  := Next_Reg (Ctx.E, "usd2");
               IV_S  : constant String  := Next_Reg (Ctx.E, "usiv");
               Hdr_L : constant String  := Next_Label (Ctx.E, "useq_h");
               Bdy_L : constant String  := Next_Label (Ctx.E, "useq_b");
               Nxt_L : constant String  := Next_Label (Ctx.E, "useq_n");
               Cur_I : constant String  := Next_Reg (Ctx.E, "usi");
               Cnd   : constant String  := Next_Reg (Ctx.E, "usc");
               P1B   : constant String  := Next_Reg (Ctx.E, "usp1");
               P2B   : constant String  := Next_Reg (Ctx.E, "usp2");
               B1    : constant String  := Next_Reg (Ctx.E, "usb1");
               B2    : constant String  := Next_Reg (Ctx.E, "usb2");
               Beq   : constant String  := Next_Reg (Ctx.E, "usbe");
               Nxt_I : constant String  := Next_Reg (Ctx.E, "usni");
               Cmp_L : constant String  := Next_Label (Ctx.E, "useq_c");
            begin
               Emit_Entry_Alloca (Ctx.E, Res_Slot & " = alloca.ptr 1, align 1");
               Emit_Entry_Alloca (Ctx.E, IV_S & " = alloca.ptr 8, align 8");
               Emit_Inst (Ctx.E, "store.i8 1, " & Res_Slot & ", align 1");
               Emit_Inst (Ctx.E, L1A & " = ptr_add.i64 " & P1 & ", 16");
               Emit_Inst (Ctx.E, L2A & " = ptr_add.i64 " & P2 & ", 16");
               Emit_Inst (Ctx.E, L1 & " = load.i32 " & L1A & ", align 4");
               Emit_Inst (Ctx.E, L2 & " = load.i32 " & L2A & ", align 4");
               Emit_Inst (Ctx.E, Leq & " = cmp_eq.i32 " & L1 & ", " & L2);
               Emit_Term (Ctx.E, "br " & Leq & ", " & Cmp_L & ", " & Fail_Lbl);
               Emit_Label (Ctx.E, Cmp_L);
               Emit_Inst (Ctx.E, D1A & " = ptr_add.i64 " & P1 & ", 8");
               Emit_Inst (Ctx.E, D2A & " = ptr_add.i64 " & P2 & ", 8");
               Emit_Inst (Ctx.E, D1 & " = load.ptr " & D1A & ", align 8");
               Emit_Inst (Ctx.E, D2 & " = load.ptr " & D2A & ", align 8");
               declare
                  L64    : constant String := Emit_Widen_To_I64 (Ctx, L1, "i32", False);
                  BLen_U : Unbounded_String := To_Unbounded_String (L64);
               begin
                  if Is_W then
                     BLen_U := To_Unbounded_String (Next_Reg (Ctx.E, "uswb"));
                     Emit_Inst (Ctx.E, To_String (BLen_U) & " = shl.i64 " & L64 & ", 1");
                  end if;
                  Emit_Inst (Ctx.E, "store.i64 0, " & IV_S & ", align 8");
                  Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Emit_Label (Ctx.E, Hdr_L);
                  Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_S & ", align 8");
                  Emit_Inst (Ctx.E, Cnd & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (BLen_U));
               end;
               Emit_Term (Ctx.E, "br " & Cnd & ", " & Bdy_L & ", " & Done_Lbl);
               Emit_Label (Ctx.E, Bdy_L);
               Emit_Inst (Ctx.E, P1B & " = ptr_add.i64 " & D1 & ", " & Cur_I);
               Emit_Inst (Ctx.E, P2B & " = ptr_add.i64 " & D2 & ", " & Cur_I);
               Emit_Inst (Ctx.E, B1 & " = load.i8 " & P1B & ", align 1");
               Emit_Inst (Ctx.E, B2 & " = load.i8 " & P2B & ", align 1");
               Emit_Inst (Ctx.E, Beq & " = cmp_eq.i8 " & B1 & ", " & B2);
               Emit_Term (Ctx.E, "br " & Beq & ", " & Nxt_L & ", " & Fail_Lbl);
               Emit_Label (Ctx.E, Nxt_L);
               Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
               Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_S & ", align 8");
               Emit_Term (Ctx.E, "jmp " & Hdr_L);
               Emit_Label (Ctx.E, Fail_Lbl);
               Emit_Inst (Ctx.E, "store.i8 0, " & Res_Slot & ", align 1");
               Emit_Term (Ctx.E, "jmp " & Done_Lbl);
               Emit_Label (Ctx.E, Done_Lbl);
               Emit_Inst (Ctx.E, Out_R & " = load.i8 " & Res_Slot & ", align 1");
               return Out_R;
            end;
         end if;
      end;

      -- RM 4.5.2(14)/(24): For tagged types (including tagged components of composites
      -- and tagged record extensions), incorporate user-defined primitive "=":
      --  (a) If Rec_Type itself declares a user-defined "=" (and we are not inside it),
      --      call it directly (handles tagged components in records & arrays, C452001!).
      --  (b) Otherwise, if an ancestor tagged type declares a user-defined "=", call
      --      the ancestor's "=" for the inherited part AND compare extended components
      --      structurally (handles non-limited tagged record extensions, C340001!).
      if Get_Type_Info (Ctx, Rec_Type).Is_Tagged or else Is_Tagged (Rec_Type) then
         declare
            Own_Eq : constant Node_Id := Find_Own_Tagged_User_Eq (Rec_Type);
         begin
            if Node_Valid (Own_Eq) then
               return Emit_Call_User_Eq (Own_Eq);
            end if;
         end;

         declare
            Cur   : Node_Id := Get_Parent_Record_Type (Ctx, Unwrap_Record_Decl (Rec_Type));
            Depth : Natural := 0;
         begin
            while Node_Valid (Cur) and then Depth < 32 loop
               declare
                  PEq : constant Node_Id := Find_Own_Tagged_User_Eq (Cur);
               begin
                  if Node_Valid (PEq) then
                     Stop_Anc := Cur;
                     Anc_Eq   := PEq;
                     exit;
                  end if;
               end;
               Cur   := Get_Parent_Record_Type (Ctx, Cur);
               Depth := Depth + 1;
            end loop;
         end;
      end if;

      Collect_Record_Components (Ctx, Rec_Type, Comps, Stop_At => Stop_Anc);
      if Comp_Vecs.Is_Empty (Comps) and then not Node_Valid (Anc_Eq) then
         return Emit_Int_Const (Ctx, 1, "i8", "req");
      end if;

      Emit_Entry_Alloca (Ctx.E, Res_Slot & " = alloca.ptr 1, align 1");
      Emit_Inst (Ctx.E, "store.i8 1, " & Res_Slot & ", align 1");

      if Node_Valid (Anc_Eq) then
         declare
            PEq_R  : constant String := Emit_Call_User_Eq (Anc_Eq);
            Next_L : constant String := Next_Label (Ctx.E, "req_anc");
         begin
            Emit_Term (Ctx.E, "br " & PEq_R & ", " & Next_L & ", " & Fail_Lbl);
            Emit_Label (Ctx.E, Next_L);
         end;
      end if;

      -- Compare all discriminants and non-variant components (beyond Stop_Anc)
      for CI in 1 .. Natural (Comp_Vecs.Length (Comps)) loop
         declare
            C : constant Comp_Entry := Comp_Vecs.Element (Comps, CI);
         begin
            if not C.In_Variant then
               Emit_Compare_Single_Comp (C);
            end if;
         end;
      end loop;

      -- Compare active variant parts along the record inheritance chain (stopping at Stop_Anc)
      Walk_Cmp_Vars (Ctx, Rec_Type, P1, Rec_Type, Comps, "rv", Stop_Anc => Stop_Anc);

      Emit_Term (Ctx.E, "jmp " & Done_Lbl);

      Emit_Label (Ctx.E, Fail_Lbl);
      Emit_Inst (Ctx.E, "store.i8 0, " & Res_Slot & ", align 1");
      Emit_Term (Ctx.E, "jmp " & Done_Lbl);

      Emit_Label (Ctx.E, Done_Lbl);
      Emit_Inst (Ctx.E, Out_R & " = load.i8 " & Res_Slot & ", align 1");
      return Out_R;
   end Emit_Record_Equal;

end A95_CG_Expr.Composite;
