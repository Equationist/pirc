-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ASIS -> PIR expression code generation, scalar operations (signed, modular,
-- float, ordinary & decimal fixed), conversions, and runtime checks.

with Ada.Unchecked_Conversion;
with A95_CG_Expr.Arrays;
with A95_CG_Expr.Attrs;
with A95_CG_Expr.Call;
with A95_CG_Expr.Composite;
with A95_Sem;
with A95_Sem.Types;
with A95_Univ;
with Asis;
with Asis.Store; use Asis.Store;
with Pir_Emit;

package body A95_CG_Expr is

   use A95_Sem;
   use A95_Sem.Types;
   use type A95_Univ.Static_Val_Kind;
   use all type Asis.Element_Kinds;
   use all type Asis.Defining_Name_Kinds;
   use all type Asis.Declaration_Kinds;
   use all type Asis.Declaration_Origins;
   use all type Asis.Definition_Kinds;
   use all type Asis.Type_Kinds;
   use all type Asis.Constraint_Kinds;
   use all type Asis.Discrete_Range_Kinds;
   use all type Asis.Expression_Kinds;
   use all type Asis.Operator_Kinds;
   use all type Asis.Attribute_Kinds;
   use all type Asis.Trait_Kinds;
   use all type Asis.Unit_Origins;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   function F64_To_U64 is new Ada.Unchecked_Conversion (IEEE_Float_64, Unsigned_64);
   function F32_To_U32 is new Ada.Unchecked_Conversion (IEEE_Float_32, Unsigned_32);

   function Hex_U64 (V : Unsigned_64) return String is
      Hex : constant String := "0123456789abcdef";
      Res : String (1 .. 16);
      Cur : Unsigned_64 := V;
   begin
      for I in reverse 1 .. 16 loop
         Res (I) := Hex (Natural (Cur and 16#F#) + 1);
         Cur := Shift_Right (Cur, 4);
      end loop;
      return Res;
   end Hex_U64;

   function Hex_U32 (V : Unsigned_32) return String is
      Hex : constant String := "0123456789abcdef";
      Res : String (1 .. 8);
      Cur : Unsigned_32 := V;
   begin
      for I in reverse 1 .. 8 loop
         Res (I) := Hex (Natural (Cur and 16#F#) + 1);
         Cur := Shift_Right (Cur, 4);
      end loop;
      return Res;
   end Hex_U32;

   function U64_Img (V : Unsigned_64) return String is
      S : constant String := Unsigned_64'Image (V);
   begin
      if S (S'First) = ' ' then
         return S (S'First + 1 .. S'Last);
      end if;
      return S;
   end U64_Img;

   function Resolve_Mark_Type (Mark : Node_Id) return Node_Id is
      M : Node_Id := Mark;
   begin
      if not Node_Valid (M) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (M);
      begin
         if R.Elem_Kind = A_Definition and then R.Def_Kind = A_Subtype_Indication then
            if Node_Valid (R.Sem_Type) then
               return R.Sem_Type;
            end if;
            M := R.C1;
         end if;
      end;
      if not Node_Valid (M) then
         return Nil_Node_Id;
      end if;
      declare
         R : constant Node_Rec := Get_Node (M);
      begin
         if R.Elem_Kind = A_Declaration then
            return M;
         elsif Node_Valid (R.Sem_Type) then
            return R.Sem_Type;
         elsif Node_Valid (R.Sem_Def) then
            return Decl_Of_Def_Name (R.Sem_Def);
         elsif R.Elem_Kind = An_Expression and then R.Expr_Kind = A_Selected_Component
           and then Node_Valid (R.C2)
         then
            declare
               SR : constant Node_Rec := Get_Node (R.C2);
            begin
               if Node_Valid (SR.Sem_Type) then
                  return SR.Sem_Type;
               elsif Node_Valid (SR.Sem_Def) then
                  return Decl_Of_Def_Name (SR.Sem_Def);
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Resolve_Mark_Type;

   function Is_Concrete_Type (Ctx : Context; T : Node_Id) return Boolean is
   begin
      if not Node_Valid (T) then
         return False;
      end if;
      if Ctx.Sem /= null and then Is_Universal (Ctx.Sem.all, T) then
         return False;
      end if;
      return True;
   end Is_Concrete_Type;

   function Pick_Type (Ctx : Context; Expr_T, Target_T : Node_Id) return Node_Id is
   begin
      if Is_Concrete_Type (Ctx, Expr_T) then
         return Expr_T;
      elsif Is_Concrete_Type (Ctx, Target_T) then
         return Target_T;
      elsif Node_Valid (Expr_T) then
         return Expr_T;
      else
         return Target_T;
      end if;
   end Pick_Type;

   function Get_Fixed_Small_UR (Ctx : Context; T : Node_Id) return A95_Univ.Univ_Real is
      Cur : Node_Id := T;
   begin
      if not Node_Valid (T) then
         return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
      end if;
      if Ctx.Sem /= null and then Base_Type_Decl (T) = Ctx.Sem.Std.Duration_Decl then
         return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
      end if;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         if Ctx.Sem /= null and then Has_Sem (Cur) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Cur);
            begin
               if SI.Has_Small then
                  return SI.Small_Val;
               elsif SI.Has_Delta then
                  return SI.Delta_Val;
               end if;
            end;
         end if;
         declare
            FT : constant Node_Id := Full_Type_Decl (Cur);
         begin
            if Ctx.Sem /= null and then Node_Valid (FT) and then FT /= Cur and then Has_Sem (FT) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, FT);
               begin
                  if SI.Has_Small then
                     return SI.Small_Val;
                  elsif SI.Has_Delta then
                     return SI.Delta_Val;
                  end if;
               end;
            end if;
            declare
               CR  : constant Node_Rec := Get_Node (Cur);
               FR  : constant Node_Rec := (if Node_Valid (FT) then Get_Node (FT) else CR);
               Nxt : Node_Id := Nil_Node_Id;
            begin
               if CR.Elem_Kind = A_Definition and then CR.Def_Kind = A_Subtype_Indication then
                  Nxt := Resolve_Mark_Type (CR.C1);
               elsif CR.Elem_Kind = A_Declaration and then CR.Decl_Kind = A_Subtype_Declaration
                 and then Node_Valid (CR.C2)
               then
                  Nxt := Resolve_Mark_Type (CR.C2);
               elsif Node_Valid (FR.C2)
                 and then Get_Node (FR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (FR.C2).Type_Kind = A_Derived_Type_Definition
                 and then Node_Valid (Get_Node (FR.C2).C1)
               then
                  Nxt := Resolve_Mark_Type (Get_Node (FR.C2).C1);
               elsif Node_Valid (FT) and then Base_Type_Decl (FT) /= Cur and then Base_Type_Decl (FT) /= FT then
                  Nxt := Base_Type_Decl (FT);
               end if;
               exit when not Node_Valid (Nxt) or else Nxt = Cur;
               Cur := Nxt;
            end;
         end;
      end loop;
      return A95_Univ.Make_Real (A95_Univ.One, A95_Univ.From_I64 (1_000_000_000));
   end Get_Fixed_Small_UR;

   function Get_Fixed_Small_F64 (Ctx : Context; T : Node_Id) return IEEE_Float_64 is
   begin
      return A95_Univ.To_F64 (Get_Fixed_Small_UR (Ctx, T));
   end Get_Fixed_Small_F64;

   function Signed_Min_For_Bits (Bits : Natural) return Integer_64 is
   begin
      case Bits is
         when 8  => return -128;
         when 16 => return -32768;
         when 32 => return -2_147_483_648;
         when others => return Integer_64'First;
      end case;
   end Signed_Min_For_Bits;

   function Signed_Max_For_Bits (Bits : Natural) return Integer_64 is
   begin
      case Bits is
         when 8  => return 127;
         when 16 => return 32767;
         when 32 => return 2_147_483_647;
         when others => return Integer_64'Last;
      end case;
   end Signed_Max_For_Bits;

   function Unsigned_Max_For_Bits (Bits : Natural) return Unsigned_64 is
   begin
      case Bits is
         when 8  => return 255;
         when 16 => return 65535;
         when 32 => return 4_294_967_295;
         when others => return Unsigned_64'Last;
      end case;
   end Unsigned_Max_For_Bits;

   procedure Scale_Fixed_Real_To_I64
     (Ctx    : Context;
      UR     : A95_Univ.Univ_Real;
      ET     : Node_Id;
      Bits   : Natural;
      Result : out Integer_64;
      Fits   : out Boolean)
   is
      use A95_Univ;
      Sm  : constant Univ_Real := Get_Fixed_Small_UR (Ctx, ET);
      Min : constant Integer_64 := Signed_Min_For_Bits (Bits);
      Max : constant Integer_64 := Signed_Max_For_Bits (Bits);
   begin
      Result := 0;
      Fits   := False;
      if not (Sm > Real_Zero) then
         return;
      end if;
      declare
         BI : constant Big_Int := Round_To_Int (UR / Sm);
      begin
         if Fits_I64 (BI) then
            declare
               V : constant Integer_64 := To_I64 (BI);
            begin
               if V >= Min and then V <= Max then
                  Result := V;
                  Fits   := True;
               end if;
            end;
         end if;
      end;
   exception
      when Constraint_Error =>
         Result := 0;
         Fits   := False;
   end Scale_Fixed_Real_To_I64;

   function Lookup_Enum_Pos (Ctx : Context; Lit_Def : Node_Id) return Integer_64 is
      Def  : Node_Id := Lit_Def;
      Decl : Node_Id;
      TDef : Node_Id;
   begin
      if not Node_Valid (Def) then
         return -1;
      end if;
      if Ctx.Sem /= null then
         if Def = Ctx.Sem.Std.False_Lit or else Get_Node (Def).Parent = Ctx.Sem.Std.False_Lit then
            return 0;
         elsif Def = Ctx.Sem.Std.True_Lit or else Get_Node (Def).Parent = Ctx.Sem.Std.True_Lit then
            return 1;
         end if;
         if Has_Sem (Def) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Def);
            begin
               if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Enum then
                  return SI.Static_Val.Enum_Pos;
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
      if Node_Valid (Decl) then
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
                     IDef : constant Node_Id := First_Def_Name (Item);
                  begin
                     if Item = Decl or else IDef = Def then
                        return Integer_64 (I - 1);
                     end if;
                  end;
               end loop;
            end;
         end if;
      end if;
      return -1;
   end Lookup_Enum_Pos;

   function Lookup_Enum_Rep_By_Pos
     (Ctx    : Context;
      Enum_T : Node_Id;
      Pos    : Integer_64) return Integer_64
   is
      Rep_V : Integer_64 := 0;
   begin
      if Ctx.Sem /= null and then Node_Valid (Enum_T) and then Pos >= 0
        and then Pos <= Integer_64 (Natural'Last)
        and then Has_Enum_Rep_Val (Ctx.Sem.all, Enum_T, Natural (Pos), Rep_V)
      then
         return Rep_V;
      end if;
      return Pos;
   end Lookup_Enum_Rep_By_Pos;

   function Lookup_Enum_Rep_For_Type
     (Ctx     : Context;
      Enum_T  : Node_Id;
      Lit_Def : Node_Id) return Integer_64
   is
      Pos   : constant Integer_64 := Lookup_Enum_Pos (Ctx, Lit_Def);
      Rep_V : Integer_64 := 0;
   begin
      if Ctx.Sem /= null and then Node_Valid (Enum_T) and then Pos >= 0
        and then Pos <= Integer_64 (Natural'Last)
        and then Has_Enum_Rep_Val (Ctx.Sem.all, Enum_T, Natural (Pos), Rep_V)
      then
         return Rep_V;
      end if;
      return Lookup_Enum_Rep (Ctx, Lit_Def);
   end Lookup_Enum_Rep_For_Type;

   function Lookup_Enum_Rep (Ctx : Context; Lit_Def : Node_Id) return Integer_64 is
      Def  : Node_Id := Lit_Def;
      Decl : Node_Id;
      TDef : Node_Id;
   begin
      if not Node_Valid (Def) then
         return 0;
      end if;
      -- Check Has_Enum_Rep on BOTH the literal specification and its defining name first!
      if Ctx.Sem /= null then
         if Has_Sem (Def) and then Get_Sem (Ctx.Sem.all, Def).Has_Enum_Rep then
            return Get_Sem (Ctx.Sem.all, Def).Enum_Rep_Val;
         end if;
         declare
            Alt : constant Node_Id :=
              (if Get_Node (Def).Elem_Kind = A_Defining_Name then Get_Node (Def).Parent
               else First_Def_Name (Def));
         begin
            if Node_Valid (Alt) and then Has_Sem (Alt)
              and then Get_Sem (Ctx.Sem.all, Alt).Has_Enum_Rep
            then
               return Get_Sem (Ctx.Sem.all, Alt).Enum_Rep_Val;
            end if;
         end;
         if Has_Sem (Def) then
            declare
               SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Def);
            begin
               if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Enum then
                  return SI.Static_Val.Enum_Pos;
               end if;
            end;
         end if;
      end if;

      -- Fast path for Standard.Boolean
      if Ctx.Sem /= null then
         if Def = Ctx.Sem.Std.False_Lit or else Get_Node (Def).Parent = Ctx.Sem.Std.False_Lit then
            return 0;
         elsif Def = Ctx.Sem.Std.True_Lit or else Get_Node (Def).Parent = Ctx.Sem.Std.True_Lit then
            return 1;
         end if;
      end if;

      if Get_Node (Def).Elem_Kind = A_Defining_Name then
         Decl := Get_Node (Def).Parent;
      else
         Decl := Def;
         Def  := First_Def_Name (Decl);
      end if;

      if Node_Valid (Decl) and then Ctx.Sem /= null and then Has_Sem (Decl) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Decl);
         begin
            if SI.Has_Enum_Rep then
               return SI.Enum_Rep_Val;
            end if;
         end;
      end if;

      -- Scan parent enumeration type definition's L1 literal list FIRST
      -- (so user-defined character enum literals get their custom rep code or ordinal pos!)
      if Node_Valid (Decl) then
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
                     IDef : constant Node_Id := First_Def_Name (Item);
                  begin
                     if Item = Decl or else IDef = Def then
                        if Ctx.Sem /= null then
                           if Has_Sem (Item) and then Get_Sem (Ctx.Sem.all, Item).Has_Enum_Rep then
                              return Get_Sem (Ctx.Sem.all, Item).Enum_Rep_Val;
                           elsif Node_Valid (IDef) and then Has_Sem (IDef)
                             and then Get_Sem (Ctx.Sem.all, IDef).Has_Enum_Rep
                           then
                              return Get_Sem (Ctx.Sem.all, IDef).Enum_Rep_Val;
                           end if;
                        end if;
                        return Integer_64 (I - 1);
                     end if;
                  end;
               end loop;
            end;
         end if;
      end if;

      -- Fallback to Character'Pos ONLY for Standard.Character / Standard.Wide_Character
      if Node_Valid (Def) and then Get_Node (Def).Def_Name_Kind = A_Defining_Character_Literal then
         declare
            Owner_T : Node_Id := Nil_Node_Id;
            Is_Std_Char : Boolean := True;
         begin
            if Node_Valid (Decl) then
               TDef := Get_Node (Decl).Parent;
               if Node_Valid (TDef) then
                  Owner_T := Get_Node (TDef).Parent;
               end if;
            end if;
            if Ctx.Sem /= null and then Node_Valid (Owner_T) then
               Is_Std_Char :=
                 Owner_T = Ctx.Sem.Std.Character_Decl
                 or else Owner_T = Ctx.Sem.Std.Wide_Char_Decl;
            end if;
            if Is_Std_Char then
               declare
                  S : constant String := Name_Text (Get_Node (Def).Name);
               begin
                  if S'Length = 3 and then S (S'First) = ''' and then S (S'Last) = ''' then
                     return Integer_64 (Character'Pos (S (S'First + 1)));
                  end if;
               end;
            end if;
         end;
      end if;

      return 0;
   end Lookup_Enum_Rep;

   -- =========================================================================
   -- Scalar Constants & Integer/Float Conversions
   -- =========================================================================

   function Int_Bits_Of_Pir (Pir_Ty : String) return Natural is
   begin
      if Pir_Ty = "i8" then
         return 8;
      elsif Pir_Ty = "i16" then
         return 16;
      elsif Pir_Ty = "i32" then
         return 32;
      elsif Pir_Ty = "i64" or else Pir_Ty = "ptr" then
         return 64;
      elsif Pir_Ty = "i128" then
         return 128;
      else
         return 32;
      end if;
   end Int_Bits_Of_Pir;

   function Emit_Int_Const
     (Ctx    : in out Context;
      Val    : Integer_64;
      Pir_Ty : String;
      Prefix : String := "c") return String
   is
      R : constant String := Pir_Emit.Next_Reg (Ctx.E, Prefix);
   begin
      if Pir_Ty = "ptr" then
         if Val = 0 then
            Pir_Emit.Emit_Inst (Ctx.E, R & " = const.ptr null");
         else
            declare
               I64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "pi");
            begin
               Pir_Emit.Emit_Inst
                 (Ctx.E, I64 & " = const.i64 " & Pir_Emit.Img (Long_Long_Integer (Val)));
               Pir_Emit.Emit_Inst (Ctx.E, R & " = inttoptr.ptr " & I64);
            end;
         end if;
         return R;
      end if;

      Pir_Emit.Emit_Inst
        (Ctx.E, R & " = const." & Pir_Ty & " " & Pir_Emit.Img (Long_Long_Integer (Val)));
      return R;
   end Emit_Int_Const;

   function Emit_U64_Const
     (Ctx    : in out Context;
      Val    : Unsigned_64;
      Pir_Ty : String;
      Prefix : String := "uc") return String
   is
      R : constant String := Pir_Emit.Next_Reg (Ctx.E, Prefix);
   begin
      Pir_Emit.Emit_Inst (Ctx.E, R & " = const." & Pir_Ty & " " & U64_Img (Val));
      return R;
   end Emit_U64_Const;

   function Emit_Float_Const
     (Ctx    : in out Context;
      FV     : IEEE_Float_64;
      Pir_Ty : String;
      Prefix : String := "fc") return String
   is
      R : constant String := Pir_Emit.Next_Reg (Ctx.E, Prefix);
   begin
      if Pir_Ty = "f32" then
         declare
            Bits32 : Unsigned_32;
         begin
            if FV > IEEE_Float_64 (IEEE_Float_32'Last) then
               Bits32 := 16#7F80_0000#;
            elsif FV < IEEE_Float_64 (IEEE_Float_32'First) then
               Bits32 := 16#FF80_0000#;
            else
               Bits32 := F32_To_U32 (IEEE_Float_32 (FV));
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, R & " = const.f32 f32:0x" & Hex_U32 (Bits32));
         end;
      else
         Pir_Emit.Emit_Inst (Ctx.E, R & " = const.f64 f64:0x" & Hex_U64 (F64_To_U64 (FV)));
      end if;
      return R;
   end Emit_Float_Const;

   function Emit_Fixed_Real_Const
     (Ctx    : in out Context;
      UR     : A95_Univ.Univ_Real;
      ET     : Node_Id;
      ETI    : Type_Info;
      Prefix : String := "fx") return Expr_Val
   is
      PT   : constant String := (if Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i64");
      Bits : constant Natural := Int_Bits_Of_Pir (PT);
      Sc   : Integer_64 := 0;
      Fits : Boolean := False;
      Res  : Expr_Val;
   begin
      Scale_Fixed_Real_To_I64 (Ctx, UR, ET, Bits, Sc, Fits);
      Res.Kind     := EK_Scalar;
      Res.Ada_Type := ET;
      Res.Pir_Type := To_Unbounded_String (PT);
      Res.Align    := Natural'Max (1, ETI.Align);
      if not Fits then
         Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
         Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, Prefix));
      else
         Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Sc, PT, Prefix));
      end if;
      return Res;
   end Emit_Fixed_Real_Const;

   function Emit_Widen_To_I64
     (Ctx         : in out Context;
      Val_Reg     : String;
      Pir_Ty      : String;
      Is_Unsigned : Boolean) return String
   is
   begin
      if Pir_Ty = "i64" then
         return Val_Reg;
      elsif Pir_Ty = "ptr" then
         declare
            R : constant String := Pir_Emit.Next_Reg (Ctx.E, "p2i");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = ptrtoint.i64 " & Val_Reg);
            return R;
         end;
      elsif Pir_Ty = "i128" then
         declare
            R : constant String := Pir_Emit.Next_Reg (Ctx.E, "tr");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = trunc.i64 " & Val_Reg);
            return R;
         end;
      else
         declare
            R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ext");
            Op : constant String := (if Is_Unsigned then "zext.i64 " else "sext.i64 ");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = " & Op & Val_Reg);
            return R;
         end;
      end if;
   end Emit_Widen_To_I64;

   function Emit_Int_Convert
     (Ctx         : in out Context;
      Val_Reg     : String;
      From_Ty     : String;
      To_Ty       : String;
      Is_Unsigned : Boolean := False) return String
   is
      FB : constant Natural := Int_Bits_Of_Pir (From_Ty);
      TB : constant Natural := Int_Bits_Of_Pir (To_Ty);
   begin
      if Val_Reg'Length = 0 or else From_Ty'Length = 0 then
         if To_Ty = "ptr" then
            declare
               R : constant String := Pir_Emit.Next_Reg (Ctx.E, "zptr");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, R & " = const.ptr null");
               return R;
            end;
         elsif To_Ty = "f32" or else To_Ty = "f64" then
            return Emit_Float_Const (Ctx, 0.0, To_Ty, "zf");
         else
            return Emit_Int_Const (Ctx, 0, To_Ty, "z");
         end if;
      end if;

      -- Materialize bare numeric literals (e.g. "0", "1") directly as target-typed constants
      -- so we never emit invalid equal-width casts like `zext.i64 1`.
      if Val_Reg (Val_Reg'First) /= '%' and then To_Ty /= "ptr"
        and then To_Ty /= "f32" and then To_Ty /= "f64"
      then
         declare
            Imm_V : Integer_64 := 0;
            Parsed : Boolean := False;
         begin
            begin
               Imm_V := Integer_64'Value (Val_Reg);
               Parsed := True;
            exception
               when others => Parsed := False;
            end;
            if Parsed then
               if TB < 64 then
                  if Is_Unsigned then
                     Imm_V := Integer_64 (Unsigned_64 (Imm_V) and (Shift_Left (Unsigned_64 (1), TB) - 1));
                  end if;
               end if;
               return Emit_Int_Const (Ctx, Imm_V, To_Ty, "icv");
            end if;
         end;
      end if;

      if From_Ty = To_Ty then
         return Val_Reg;
      end if;

      if From_Ty = "ptr" then
         declare
            I64 : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, "ptr", True);
         begin
            return Emit_Int_Convert (Ctx, I64, "i64", To_Ty, True);
         end;
      end if;

      if To_Ty = "ptr" then
         declare
            I64 : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, From_Ty, Is_Unsigned);
            R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "i2p");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = inttoptr.ptr " & I64);
            return R;
         end;
      end if;

      if TB = FB then
         return Val_Reg;
      end if;

      declare
         R : constant String := Pir_Emit.Next_Reg (Ctx.E, "icv");
      begin
         if TB > FB then
            if Is_Unsigned then
               Pir_Emit.Emit_Inst (Ctx.E, R & " = zext." & To_Ty & " " & Val_Reg);
            else
               Pir_Emit.Emit_Inst (Ctx.E, R & " = sext." & To_Ty & " " & Val_Reg);
            end if;
         else
            Pir_Emit.Emit_Inst (Ctx.E, R & " = trunc." & To_Ty & " " & Val_Reg);
         end if;
         return R;
      end;
   end Emit_Int_Convert;

   -- =========================================================================
   -- Modular Masking (Power-of-2 & Arbitrary Non-Power-of-2 Moduli)
   -- =========================================================================

   function Emit_Mod_Mask
     (Ctx      : in out Context;
      Val_Reg  : String;
      Pir_Ty   : String;
      Mod_Type : Node_Id) return String
   is
      MTI  : constant Type_Info := Get_Type_Info (Ctx, Mod_Type);
      M    : Unsigned_64;
      Bits : constant Natural := Int_Bits_Of_Pir (Pir_Ty);
   begin
      if not MTI.Is_Modular then
         return Val_Reg;
      end if;
      M := MTI.Modulus_U64;

      -- Modulus 2**64 (encoded as 0) or exact register bit-width power of 2
      if M = 0 then
         return Val_Reg;
      end if;
      if Bits < 64 and then M = Shift_Left (Unsigned_64 (1), Bits) then
         return Val_Reg;
      end if;

      -- Power-of-two modulus: fast bitwise AND with (M - 1)
      if (M and (M - 1)) = 0 then
         declare
            Mask : constant String := Emit_U64_Const (Ctx, M - 1, Pir_Ty, "mm");
            R    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mod");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = and." & Pir_Ty & " " & Val_Reg & ", " & Mask);
            return R;
         end;
      end if;

      -- Arbitrary non-power-of-two modulus: unsigned remainder
      declare
         MC : constant String := Emit_U64_Const (Ctx, M, Pir_Ty, "mc");
         R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mod");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, R & " = rem_u." & Pir_Ty & " " & Val_Reg & ", " & MC);
         return R;
      end;
   end Emit_Mod_Mask;

   -- =========================================================================
   -- Runtime Checks
   -- =========================================================================

   procedure Emit_Check_Fail_If (Ctx : in out Context; Cond_Reg : String; Tag : String := "") is
      Eff_Tag : constant String :=
        (if Tag'Length > 0 and then Tag (Tag'First) = '@'
         then Tag else Constraint_Error_Tag (Ctx));
   begin
      if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      declare
         FL : constant String := Pir_Emit.Next_Label (Ctx.E, "chk_fail");
         OL : constant String := Pir_Emit.Next_Label (Ctx.E, "chk_ok");
      begin
         Pir_Emit.Emit_Term (Ctx.E, "br " & Cond_Reg & ", " & FL & ", " & OL);
         Pir_Emit.Emit_Label (Ctx.E, FL);
         Emit_Raise_Tag (Ctx, Eff_Tag);
         Pir_Emit.Emit_Label (Ctx.E, OL);
      end;
   end Emit_Check_Fail_If;

   -- =========================================================================
   -- Custom Enumeration Representation Code Mapping (RM 13.4)
   -- =========================================================================

   procedure Ensure_Enum_Rep_Table
     (Ctx     : in out Context;
      Enum_T  : Node_Id;
      Tbl_Sym : out Unbounded_String;
      Count   : out Natural)
   is
      Base_T : constant Node_Id := Base_Type_Decl (Enum_T);
      Full_T : constant Node_Id := Full_Type_Decl (Base_T);
      Root_T : constant Node_Id := Root_Type_Decl (Base_T);
      TDef   : Node_Id := Nil_Node_Id;
   begin
      Tbl_Sym := Null_Unbounded_String;
      Count   := 0;
      if not Node_Valid (Root_T) then
         return;
      end if;
      TDef := Get_Node (Root_T).C2;
      if not Node_Valid (TDef)
        or else Get_Node (TDef).Def_Kind /= A_Type_Definition
        or else Get_Node (TDef).Type_Kind /= An_Enumeration_Type_Definition
      then
         return;
      end if;

      declare
         Lits  : constant List_Slice := Get_Node (TDef).L1;
         Cnt   : constant Natural := List_Length (Lits);
         Sym_N : constant Node_Id := (if Node_Valid (Full_T) then Full_T else Root_T);
         Mng   : constant String := Mangle_Name (Ctx, Sym_N, "erep");
         Sym   : constant String := (if Mng'Length > 0 and then Mng (Mng'First) = '@' then Mng else "@" & Mng);
      begin
         Count   := Cnt;
         Tbl_Sym := To_Unbounded_String (Sym);
         if Cnt = 0 or else Pir_Emit.Has_Symbol (Ctx.E, Sym) then
            return;
         end if;
         declare
            Buf : Unbounded_String := To_Unbounded_String (Sym & " = data align 8 { ");
         begin
            for I in 1 .. Cnt loop
               if I > 1 then
                  Append (Buf, ", ");
               end if;
               declare
                  Rep_V : Integer_64 := 0;
               begin
                  if Ctx.Sem /= null
                    and then Has_Enum_Rep_Val (Ctx.Sem.all, Enum_T, I - 1, Rep_V)
                  then
                     null;
                  else
                     Rep_V := Lookup_Enum_Rep (Ctx, List_Item (Lits, I));
                  end if;
                  Append (Buf, "i64 " & Pir_Emit.Img (Long_Long_Integer (Rep_V)));
               end;
            end loop;
            Append (Buf, " }");
            Pir_Emit.Add_Data_Decl (Ctx.E, Sym, To_String (Buf));
         end;
      end;
   end Ensure_Enum_Rep_Table;

   function Emit_Enum_Pos_To_Rep
     (Ctx     : in out Context;
      Pos_Reg : String;
      Pos_Pir : String;
      Enum_T  : Node_Id) return String
   is
      TI      : constant Type_Info := Get_Type_Info (Ctx, Enum_T);
      Dst_Pir : constant String := (if Length (TI.Pir_Type) > 0 then To_String (TI.Pir_Type) else Pos_Pir);
      Tbl_Sym : Unbounded_String;
      Cnt     : Natural := 0;
   begin
      if not TI.Has_Enum_Rep then
         if Pos_Pir = Dst_Pir then
            return Pos_Reg;
         else
            return Emit_Int_Convert (Ctx, Pos_Reg, Pos_Pir, Dst_Pir, TI.Is_Unsigned);
         end if;
      end if;

      Ensure_Enum_Rep_Table (Ctx, Enum_T, Tbl_Sym, Cnt);
      if Cnt = 0 or else Length (Tbl_Sym) = 0 then
         if Pos_Pir = Dst_Pir then
            return Pos_Reg;
         else
            return Emit_Int_Convert (Ctx, Pos_Reg, Pos_Pir, Dst_Pir, TI.Is_Unsigned);
         end if;
      end if;

      declare
         Pos64 : constant String := Emit_Widen_To_I64 (Ctx, Pos_Reg, Pos_Pir, False);
         Zero  : constant String := Emit_Int_Const (Ctx, 0, "i64", "ez");
         CntC  : constant String := Emit_Int_Const (Ctx, Integer_64 (Cnt), "i64", "ec");
         Lt0   : constant String := Pir_Emit.Next_Reg (Ctx.E, "elt0");
         GeC   : constant String := Pir_Emit.Next_Reg (Ctx.E, "egec");
         Bad   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ebad");
         BaseP : constant String := Pir_Emit.Next_Reg (Ctx.E, "etbl");
         Off   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eoff");
         EP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "eep");
         Rep64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "erep");
      begin
         if Ctx.Enable_Checks then
            Pir_Emit.Emit_Inst (Ctx.E, Lt0 & " = cmp_lt_s.i64 " & Pos64 & ", " & Zero);
            Pir_Emit.Emit_Inst (Ctx.E, GeC & " = cmp_ge_s.i64 " & Pos64 & ", " & CntC);
            Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & Lt0 & ", " & GeC);
            Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
         end if;
         Pir_Emit.Emit_Inst (Ctx.E, BaseP & " = addr " & To_String (Tbl_Sym));
         Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Pos64 & ", 8");
         Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & BaseP & ", " & Off);
         Pir_Emit.Emit_Inst (Ctx.E, Rep64 & " = load.i64 " & EP & ", align 8");
         return Emit_Int_Convert (Ctx, Rep64, "i64", Dst_Pir, TI.Is_Unsigned);
      end;
   end Emit_Enum_Pos_To_Rep;

   function Emit_Enum_Rep_To_Pos
     (Ctx     : in out Context;
      Rep_Reg : String;
      Rep_Pir : String;
      Enum_T  : Node_Id) return String
   is
      TI      : constant Type_Info := Get_Type_Info (Ctx, Enum_T);
      Tbl_Sym : Unbounded_String;
      Cnt     : Natural := 0;
   begin
      if not TI.Has_Enum_Rep then
         return Rep_Reg;
      end if;

      Ensure_Enum_Rep_Table (Ctx, Enum_T, Tbl_Sym, Cnt);
      if Cnt = 0 or else Length (Tbl_Sym) = 0 then
         return Rep_Reg;
      end if;

      declare
         Rep64 : constant String := Emit_Widen_To_I64 (Ctx, Rep_Reg, Rep_Pir, TI.Is_Unsigned);
         IdxP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "epos_p");
         BaseP : constant String := Pir_Emit.Next_Reg (Ctx.E, "etbl");
         CntC  : constant String := Emit_Int_Const (Ctx, Integer_64 (Cnt), "i64", "ec");
         HdrL  : constant String := Pir_Emit.Next_Label (Ctx.E, "erep_hdr");
         ChkL  : constant String := Pir_Emit.Next_Label (Ctx.E, "erep_chk");
         NxtL  : constant String := Pir_Emit.Next_Label (Ctx.E, "erep_nxt");
         NfL   : constant String := Pir_Emit.Next_Label (Ctx.E, "erep_nf");
         OkL   : constant String := Pir_Emit.Next_Label (Ctx.E, "erep_ok");
         Cur   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ecur");
         Done  : constant String := Pir_Emit.Next_Reg (Ctx.E, "edone");
         Off   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eoff");
         EP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "eep");
         Val   : constant String := Pir_Emit.Next_Reg (Ctx.E, "eval");
         Hit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ehit");
         Inc   : constant String := Pir_Emit.Next_Reg (Ctx.E, "einc");
         Pos64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "epos");
      begin
         Pir_Emit.Emit_Entry_Alloca (Ctx.E, IdxP & " = alloca i64, align 8");
         Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IdxP & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, BaseP & " = addr " & To_String (Tbl_Sym));
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & HdrL);

         Pir_Emit.Emit_Label (Ctx.E, HdrL);
         Pir_Emit.Emit_Inst (Ctx.E, Cur & " = load.i64 " & IdxP & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, Done & " = cmp_ge_s.i64 " & Cur & ", " & CntC);
         Pir_Emit.Emit_Term (Ctx.E, "br " & Done & ", " & NfL & ", " & ChkL);

         Pir_Emit.Emit_Label (Ctx.E, ChkL);
         Pir_Emit.Emit_Inst (Ctx.E, Off & " = mul.i64 " & Cur & ", 8");
         Pir_Emit.Emit_Inst (Ctx.E, EP & " = ptr_add.i64 " & BaseP & ", " & Off);
         Pir_Emit.Emit_Inst (Ctx.E, Val & " = load.i64 " & EP & ", align 8");
         Pir_Emit.Emit_Inst (Ctx.E, Hit & " = cmp_eq.i64 " & Val & ", " & Rep64);
         Pir_Emit.Emit_Term (Ctx.E, "br " & Hit & ", " & OkL & ", " & NxtL);

         Pir_Emit.Emit_Label (Ctx.E, NxtL);
         Pir_Emit.Emit_Inst (Ctx.E, Inc & " = add.i64 " & Cur & ", 1");
         Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Inc & ", " & IdxP & ", align 8");
         Pir_Emit.Emit_Term (Ctx.E, "jmp " & HdrL);

         Pir_Emit.Emit_Label (Ctx.E, NfL);
         Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));

         Pir_Emit.Emit_Label (Ctx.E, OkL);
         Pir_Emit.Emit_Inst (Ctx.E, Pos64 & " = load.i64 " & IdxP & ", align 8");
         return Emit_Int_Convert (Ctx, Pos64, "i64", Rep_Pir, False);
      end;
   end Emit_Enum_Rep_To_Pos;

   procedure Emit_Null_Check (Ctx : in out Context; Ptr_Reg : String) is
   begin
      if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      declare
         C : constant String := Pir_Emit.Next_Reg (Ctx.E, "nchk");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, C & " = cmp_eq.ptr " & Ptr_Reg & ", null");
         Emit_Check_Fail_If (Ctx, C, Constraint_Error_Tag (Ctx));
      end;
   end Emit_Null_Check;

   function Emit_Tag_Membership
     (Ctx           : in out Context;
      Obj_Ptr       : String;
      Target_Tagged : Node_Id) return String
   is
      Obj_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "otag");
      T_Sym   : constant String := Ensure_Tag_Descriptor (Ctx, Specific_Type_Of (Target_Tagged));
      Tgt_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "ttag");
      Res     : Unbounded_String;
   begin
      Pir_Emit.Emit_Inst (Ctx.E, Obj_Tag & " = load.ptr " & Obj_Ptr & ", align 8");
      Pir_Emit.Emit_Inst (Ctx.E, Tgt_Tag & " = addr " & T_Sym);
      Emit_Call_Or_Invoke
        (Ctx      => Ctx,
         Func_Sym => "@__ada_tag_is_descendant",
         Args_Str => Obj_Tag & ", " & Tgt_Tag,
         Ret_Type => "i8",
         Res_Reg  => Res,
         Nounwind => True);
      return To_String (Res);
   end Emit_Tag_Membership;

   procedure Emit_Tag_Check
     (Ctx           : in out Context;
      Obj_Ptr       : String;
      Target_Tagged : Node_Id;
      Exact         : Boolean := False)
   is
   begin
      if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E) then
         return;
      end if;
      if Exact then
         declare
            Obj_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "otag");
            T_Sym   : constant String := Ensure_Tag_Descriptor (Ctx, Specific_Type_Of (Target_Tagged));
            Tgt_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "ttag");
            Bad     : constant String := Pir_Emit.Next_Reg (Ctx.E, "tbad");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Obj_Tag & " = load.ptr " & Obj_Ptr & ", align 8");
            Pir_Emit.Emit_Inst (Ctx.E, Tgt_Tag & " = addr " & T_Sym);
            Pir_Emit.Emit_Inst (Ctx.E, Bad & " = cmp_ne.ptr " & Obj_Tag & ", " & Tgt_Tag);
            Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
         end;
      else
         declare
            Ok  : constant String := Emit_Tag_Membership (Ctx, Obj_Ptr, Target_Tagged);
            Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "tbad");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Bad & " = cmp_eq.i8 " & Ok & ", 0");
            Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
         end;
      end if;
   end Emit_Tag_Check;

   procedure Emit_Range_Check
     (Ctx      : in out Context;
      Val_Reg  : String;
      Val_Pir  : String;
      Sub_Type : Node_Id)
   is
      TI : Type_Info;
   begin
      if not Ctx.Enable_Checks
        or else Pir_Emit.Is_Terminated (Ctx.E)
        or else not Node_Valid (Sub_Type)
        or else Val_Reg'Length = 0
        or else Val_Pir'Length = 0
      then
         return;
      end if;
      if Ctx.Sem /= null and then Is_Universal (Ctx.Sem.all, Sub_Type) then
         return;
      end if;

      TI := Get_Type_Info (Ctx, Sub_Type);
      if TI.Kind /= TK_Scalar or else Val_Pir = "ptr" then
         return;
      end if;

      -- Skip range check if Sub_Type is unconstrained float without explicit range constraint
      if TI.Is_Float then
         declare
            R : constant Node_Rec := Get_Node (Sub_Type);
            Has_Constraint : Boolean := Ctx.Dyn_Sub_Lo.Contains (Sub_Type);
         begin
            if not Has_Constraint and then Ctx.Sem /= null and then Has_Sem (Sub_Type) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Sub_Type);
               begin
                  Has_Constraint := SI.Has_Static_Lo and then SI.Has_Static_Hi;
               end;
            end if;
            if not Has_Constraint and then R.Elem_Kind = A_Definition
              and then R.Def_Kind = A_Subtype_Indication
              and then Node_Valid (R.C2)
            then
               Has_Constraint := True;
            elsif not Has_Constraint and then R.Elem_Kind = A_Declaration
              and then R.Decl_Kind = A_Subtype_Declaration
              and then Node_Valid (R.C2) and then Get_Node (R.C2).Def_Kind = A_Subtype_Indication
              and then Node_Valid (Get_Node (R.C2).C2)
            then
               Has_Constraint := True;
            elsif not Has_Constraint and then R.Elem_Kind = A_Declaration
              and then R.Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (R.C2) and then Get_Node (R.C2).Def_Kind = A_Type_Definition
            then
               declare
                  TDR : constant Node_Rec := Get_Node (R.C2);
               begin
                  if TDR.Type_Kind = A_Floating_Point_Definition and then Node_Valid (TDR.C2) then
                     Has_Constraint := True;
                  elsif TDR.Type_Kind = A_Derived_Type_Definition and then Node_Valid (TDR.C1) then
                     if Get_Node (TDR.C1).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (TDR.C1).C2)
                     then
                        Has_Constraint := True;
                     else
                        declare
                           Par_T : constant Node_Id := Resolve_Mark_Type (TDR.C1);
                        begin
                           if Node_Valid (Par_T) and then Par_T /= Sub_Type then
                              if Ctx.Dyn_Sub_Lo.Contains (Par_T) then
                                 Has_Constraint := True;
                              elsif Ctx.Sem /= null and then Has_Sem (Par_T) then
                                 Has_Constraint :=
                                   Get_Sem (Ctx.Sem.all, Par_T).Has_Static_Lo
                                   and then Get_Sem (Ctx.Sem.all, Par_T).Has_Static_Hi;
                              end if;
                           end if;
                        end;
                     end if;
                  end if;
               end;
            end if;
            if not Has_Constraint then
               return;
            end if;
         end;
      end if;

      declare
         BTy : Unbounded_String;
         Lo  : Unbounded_String;
         Hi  : Unbounded_String;
      begin
         Emit_Type_Bounds (Ctx, Sub_Type, BTy, Lo, Hi);
         if Length (Lo) = 0 or else Length (Hi) = 0 then
            return;
         end if;

         declare
            BT : constant String := To_String (BTy);
            V  : Unbounded_String := To_Unbounded_String (Val_Reg);
            L  : constant String := To_String (Lo);
            H  : constant String := To_String (Hi);
            C1 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rlo");
            C2 : constant String := Pir_Emit.Next_Reg (Ctx.E, "rhi");
            Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "rbad");
         begin
            if TI.Is_Float then
               if Val_Pir /= BT then
                  declare
                     CV : constant String := Pir_Emit.Next_Reg (Ctx.E, "fcv");
                  begin
                     if Val_Pir = "f32" and then BT = "f64" then
                        Pir_Emit.Emit_Inst (Ctx.E, CV & " = fpext.f64 " & Val_Reg);
                     elsif Val_Pir = "f64" and then BT = "f32" then
                        Pir_Emit.Emit_Inst (Ctx.E, CV & " = fptrunc.f32 " & Val_Reg);
                     else
                        Pir_Emit.Emit_Inst (Ctx.E, CV & " = sitofp." & BT & " " & Val_Reg);
                     end if;
                     V := To_Unbounded_String (CV);
                  end;
               end if;
               Pir_Emit.Emit_Inst (Ctx.E, C1 & " = fcmp_ult." & BT & " " & To_String (V) & ", " & L);
               Pir_Emit.Emit_Inst (Ctx.E, C2 & " = fcmp_ugt." & BT & " " & To_String (V) & ", " & H);
            else
               -- Compare at max width to prevent silent truncation before check!
               declare
                  W_V  : constant Natural := Int_Bits_Of_Pir (Val_Pir);
                  W_B  : constant Natural := Int_Bits_Of_Pir (BT);
                  CTy  : constant String := (if W_V >= W_B then Val_Pir else BT);
                  V_C  : constant String := Emit_Int_Convert (Ctx, Val_Reg, Val_Pir, CTy, TI.Is_Unsigned);
                  L_C  : constant String := Emit_Int_Convert (Ctx, L, BT, CTy, TI.Is_Unsigned);
                  H_C  : constant String := Emit_Int_Convert (Ctx, H, BT, CTy, TI.Is_Unsigned);
               begin
                  if TI.Is_Unsigned then
                     Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_u." & CTy & " " & V_C & ", " & L_C);
                     Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_gt_u." & CTy & " " & V_C & ", " & H_C);
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_lt_s." & CTy & " " & V_C & ", " & L_C);
                     Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_gt_s." & CTy & " " & V_C & ", " & H_C);
                  end if;
               end;
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & C1 & ", " & C2);
            Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
         end;
      end;
   end Emit_Range_Check;

   -- =========================================================================
   -- Typed Scalar Conversions (RM 4.6)
   -- =========================================================================

   -- Walk subtypes and derived types to find the first Index or Discriminant constraint
   -- on an access subtype (e.g. `type T is new Parent (5 .. 7);` or `type S is new Subparent;`).
   procedure Find_Access_Constraint
     (T        : Node_Id;
      Constr   : out Node_Id;
      Acc_Base : out Node_Id)
   is
      Cur : Node_Id := T;
   begin
      Constr   := Nil_Node_Id;
      Acc_Base := Nil_Node_Id;
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            DR : constant Node_Rec := Get_Node (Cur);
         begin
            if DR.Elem_Kind = A_Definition and then DR.Def_Kind = A_Subtype_Indication then
               if Node_Valid (DR.C2)
                 and then Get_Node (DR.C2).Constraint_Kind in An_Index_Constraint | A_Discriminant_Constraint
               then
                  Constr   := DR.C2;
                  Acc_Base := Resolve_Mark_Type (DR.C1);
                  return;
               end if;
               Cur := Resolve_Mark_Type (DR.C1);
            elsif DR.Elem_Kind = A_Declaration and then DR.Decl_Kind = A_Subtype_Declaration
              and then Node_Valid (DR.C2)
              and then Get_Node (DR.C2).Def_Kind = A_Subtype_Indication
            then
               if Node_Valid (Get_Node (DR.C2).C2)
                 and then Get_Node (Get_Node (DR.C2).C2).Constraint_Kind in An_Index_Constraint | A_Discriminant_Constraint
               then
                  Constr   := Get_Node (DR.C2).C2;
                  Acc_Base := Resolve_Mark_Type (Get_Node (DR.C2).C1);
                  return;
               end if;
               Cur := Resolve_Mark_Type (Get_Node (DR.C2).C1);
            elsif DR.Elem_Kind = A_Declaration and then DR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (DR.C2)
              and then Get_Node (DR.C2).Elem_Kind = A_Definition
              and then Get_Node (DR.C2).Def_Kind = A_Type_Definition
            then
               declare
                  TD : constant Node_Rec := Get_Node (DR.C2);
               begin
                  if TD.Type_Kind = An_Access_Type_Definition
                    and then Node_Valid (TD.C1)
                    and then Get_Node (TD.C1).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (TD.C1).C2)
                    and then Get_Node (Get_Node (TD.C1).C2).Constraint_Kind in
                      An_Index_Constraint | A_Discriminant_Constraint
                  then
                     Constr   := Get_Node (TD.C1).C2;
                     Acc_Base := Cur;
                     return;
                  elsif TD.Type_Kind = A_Derived_Type_Definition and then Node_Valid (TD.C1) then
                     if Get_Node (TD.C1).Def_Kind = A_Subtype_Indication
                       and then Node_Valid (Get_Node (TD.C1).C2)
                       and then Get_Node (Get_Node (TD.C1).C2).Constraint_Kind in
                         An_Index_Constraint | A_Discriminant_Constraint
                     then
                        Constr   := Get_Node (TD.C1).C2;
                        Acc_Base := Resolve_Mark_Type (Get_Node (TD.C1).C1);
                        return;
                     end if;
                     declare
                        Nxt : constant Node_Id := Resolve_Mark_Type (TD.C1);
                     begin
                        exit when not Node_Valid (Nxt) or else Nxt = Cur;
                        Cur := Nxt;
                     end;
                  else
                     exit;
                  end if;
               end;
            else
               exit;
            end if;
         end;
      end loop;
   end Find_Access_Constraint;

   -- Walk subtypes and derived record types to find the first A_Discriminant_Constraint.
   function Find_Record_Disc_Constraint (T : Node_Id) return Node_Id is
      Cur : Node_Id := T;
   begin
      for Step in 1 .. 16 loop
         exit when not Node_Valid (Cur);
         declare
            DR : constant Node_Rec := Get_Node (Cur);
         begin
            if DR.Elem_Kind = A_Definition and then DR.Def_Kind = A_Subtype_Indication then
               if Node_Valid (DR.C2) and then Get_Node (DR.C2).Constraint_Kind = A_Discriminant_Constraint then
                  return DR.C2;
               end if;
               Cur := Resolve_Mark_Type (DR.C1);
            elsif DR.Elem_Kind = A_Declaration and then DR.Decl_Kind = A_Subtype_Declaration
              and then Node_Valid (DR.C2) and then Get_Node (DR.C2).Def_Kind = A_Subtype_Indication
            then
               if Node_Valid (Get_Node (DR.C2).C2)
                 and then Get_Node (Get_Node (DR.C2).C2).Constraint_Kind = A_Discriminant_Constraint
               then
                  return Get_Node (DR.C2).C2;
               end if;
               Cur := Resolve_Mark_Type (Get_Node (DR.C2).C1);
            elsif DR.Elem_Kind = A_Declaration and then DR.Decl_Kind = An_Ordinary_Type_Declaration
              and then Node_Valid (DR.C2)
              and then Get_Node (DR.C2).Def_Kind = A_Type_Definition
              and then Get_Node (DR.C2).Type_Kind = A_Derived_Type_Definition
              and then Node_Valid (Get_Node (DR.C2).C1)
            then
               declare
                  Sub : constant Node_Id := Get_Node (DR.C2).C1;
               begin
                  -- Do not treat a new-discriminant re-constraint (e.g. `type Child (D2) is new Parent (D2)`)
                  -- as a fixed subtype constraint!
                  if Node_Valid (DR.C1) and then Get_Node (DR.C1).Def_Kind = A_Known_Discriminant_Part then
                     return Nil_Node_Id;
                  end if;
                  if Get_Node (Sub).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (Sub).C2)
                    and then Get_Node (Get_Node (Sub).C2).Constraint_Kind = A_Discriminant_Constraint
                  then
                     return Get_Node (Sub).C2;
                  end if;
                  declare
                     Nxt : constant Node_Id := Resolve_Mark_Type (Sub);
                  begin
                     exit when not Node_Valid (Nxt) or else Nxt = Cur;
                     Cur := Nxt;
                  end;
               end;
            else
               exit;
            end if;
         end;
      end loop;
      return Nil_Node_Id;
   end Find_Record_Disc_Constraint;

   -- RM 3.8 / 4.6(48-49): Check access subtype index or discriminant constraint on non-null pointer
   procedure Emit_Access_Constraint_Check
     (Ctx      : in out Context;
      Ptr_Reg  : String;
      Dst_Type : Node_Id)
   is
      Constr   : Node_Id := Nil_Node_Id;
      Acc_Base : Node_Id := Nil_Node_Id;
   begin
      if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E) or else not Node_Valid (Dst_Type) then
         return;
      end if;

      Find_Access_Constraint (Dst_Type, Constr, Acc_Base);

      if not Node_Valid (Constr) or else not Node_Valid (Acc_Base) or else not Is_Access (Acc_Base) then
         return;
      end if;

      declare
         Des_T   : constant Node_Id  := Designated_Type (Acc_Base);
         CR      : constant Node_Rec := Get_Node (Constr);
         Is_Null : constant String   := Pir_Emit.Next_Reg (Ctx.E, "acn");
         Chk_L   : constant String   := Pir_Emit.Next_Label (Ctx.E, "ac_ck");
         Done_L  : constant String   := Pir_Emit.Next_Label (Ctx.E, "ac_ok");
      begin
         if not Node_Valid (Des_T) then
            return;
         end if;

         Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & Ptr_Reg & ", null");
         Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Null & ", " & Done_L & ", " & Chk_L);
         Pir_Emit.Emit_Label (Ctx.E, Chk_L);

         if CR.Constraint_Kind = An_Index_Constraint then
            declare
               ND  : constant Natural := Natural'Min (Max_Array_Dims, List_Length (CR.L1));
               Unp : Expr_Val;
            begin
               A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Ptr_Reg, Des_T, Unp);
               for D in 1 .. ND loop
                  declare
                     Rng_N   : constant Node_Id := List_Item (CR.L1, D);
                     Exp_Lo  : Unbounded_String;
                     Exp_Hi  : Unbounded_String;
                     Act_Lo  : constant String := To_String (Unp.First_Regs (D));
                     Act_Hi  : constant String := To_String (Unp.Last_Regs (D));
                  begin
                     if Ctx.Dyn_Sub_Lo.Contains (Rng_N) and then Ctx.Dyn_Sub_Hi.Contains (Rng_N) then
                        Exp_Lo := Ctx.Dyn_Sub_Lo.Element (Rng_N);
                        Exp_Hi := Ctx.Dyn_Sub_Hi.Element (Rng_N);
                     else
                        declare
                           RPir    : Unbounded_String;
                           RLo     : Unbounded_String;
                           RHi     : Unbounded_String;
                           Idx_T   : constant Node_Id := Array_Index_Type (Des_T, D);
                           Idx_Uns : constant Boolean :=
                             (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                              and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
                        begin
                           Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                           if Length (RLo) > 0 and then Length (RHi) > 0 then
                              Exp_Lo := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RLo), To_String (RPir), Idx_Uns));
                              Exp_Hi := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RHi), To_String (RPir), Idx_Uns));
                           end if;
                        end;
                     end if;
                     if Length (Exp_Lo) > 0 and then Length (Exp_Hi) > 0
                       and then Act_Lo'Length > 0 and then Act_Hi'Length > 0
                     then
                        declare
                           Ne_Lo : constant String := Pir_Emit.Next_Reg (Ctx.E, "acnl");
                           Ne_Hi : constant String := Pir_Emit.Next_Reg (Ctx.E, "acnh");
                           Bad   : constant String := Pir_Emit.Next_Reg (Ctx.E, "acbd");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Ne_Lo & " = cmp_ne.i64 " & Act_Lo & ", " & To_String (Exp_Lo));
                           Pir_Emit.Emit_Inst (Ctx.E, Ne_Hi & " = cmp_ne.i64 " & Act_Hi & ", " & To_String (Exp_Hi));
                           Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & Ne_Lo & ", " & Ne_Hi);
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     end if;
                  end;
               end loop;
            end;

         elsif CR.Constraint_Kind = A_Discriminant_Constraint then
            -- Collect record discriminant defining names in declaration order
            declare
               Full_R  : constant Node_Id := Full_Type_Decl (Des_T);
               RT_Dummy : constant Type_Info := Get_Type_Info (Ctx, Full_R);
               pragma Unreferenced (RT_Dummy);
               Disc_Defs : Node_Vecs.Vector;
               Disc_Types : Node_Vecs.Vector;
               Probe_R : Node_Id := Full_R;
            begin
               -- Walk up derived chain if this derived record didn't redeclare discriminants
               for Step in 1 .. 16 loop
                  exit when not Node_Valid (Probe_R);
                  declare
                     PR : constant Node_Rec := Get_Node (Probe_R);
                  begin
                     if Node_Valid (PR.C1) and then Get_Node (PR.C1).Def_Kind = A_Known_Discriminant_Part then
                        declare
                           DList : constant List_Slice := Get_Node (PR.C1).L1;
                        begin
                           for DI in 1 .. List_Length (DList) loop
                              declare
                                 DS : constant Node_Id  := List_Item (DList, DI);
                                 DR : constant Node_Rec := Get_Node (DS);
                                 DT : constant Node_Id  := Resolve_Mark_Type (DR.C1);
                              begin
                                 for NI in 1 .. List_Length (DR.L1) loop
                                    Disc_Defs.Append (List_Item (DR.L1, NI));
                                    Disc_Types.Append (DT);
                                 end loop;
                              end;
                           end loop;
                        end;
                        exit;
                     elsif Node_Valid (PR.C2)
                       and then Get_Node (PR.C2).Def_Kind = A_Type_Definition
                       and then Get_Node (PR.C2).Type_Kind in A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                       and then Node_Valid (Get_Node (PR.C2).C1)
                     then
                        declare
                           P_Next : constant Node_Id := Full_Type_Decl (Resolve_Mark_Type (Get_Node (PR.C2).C1));
                        begin
                           exit when not Node_Valid (P_Next) or else P_Next = Probe_R;
                           Probe_R := P_Next;
                        end;
                     else
                        exit;
                     end if;
                  end;
               end loop;

               for K in 1 .. List_Length (CR.L1) loop
                  declare
                     Assoc_N : constant Node_Id  := List_Item (CR.L1, K);
                     AR      : constant Node_Rec := Get_Node (Assoc_N);
                     Expr_N  : constant Node_Id  :=
                       (if AR.Elem_Kind = An_Association then AR.C2 else Assoc_N);
                     Num_Sel : constant Natural  :=
                       (if AR.Elem_Kind = An_Association and then List_Length (AR.L1) >= 1
                        then List_Length (AR.L1)
                        else 1);
                  begin
                     for SI_Idx in 1 .. Num_Sel loop
                        declare
                           Sel_N : constant Node_Id :=
                             (if AR.Elem_Kind = An_Association and then List_Length (AR.L1) >= 1
                              then List_Item (AR.L1, SI_Idx)
                              elsif AR.Elem_Kind = An_Association and then Node_Valid (AR.C1)
                              then AR.C1
                              else Nil_Node_Id);
                           D_Idx : Natural := 0;
                        begin
                           if Node_Valid (Sel_N) then
                              declare
                                 Want : constant String := To_Lower (Name_Text (Get_Node (Sel_N).Name));
                              begin
                                 for DI in 1 .. Natural (Disc_Defs.Length) loop
                                    if To_Lower (Name_Text (Get_Node (Disc_Defs.Element (DI)).Name)) = Want then
                                       D_Idx := DI;
                                       exit;
                                    end if;
                                 end loop;
                              end;
                           elsif K <= Natural (Disc_Defs.Length) then
                              D_Idx := K;
                           end if;

                           if D_Idx > 0 then
                              declare
                                 D_Def  : constant Node_Id  := Disc_Defs.Element (D_Idx);
                                 D_Type : constant Node_Id  := Disc_Types.Element (D_Idx);
                                 FKey   : constant Unsigned_64 := Make_Pair_Key (Full_R, D_Def);
                              begin
                                 if Ctx.Fields.Contains (FKey) then
                                    declare
                                       FE    : constant Field_Entry := Ctx.Fields.Element (FKey);
                                       DTI   : constant Type_Info   := Get_Type_Info (Ctx, D_Type);
                                       SP    : constant String      := Elem_Storage_Pir_Type (Ctx, DTI);
                                       Aln   : constant Natural     := Natural'Max (1, Elem_Storage_Align (DTI));
                                       FP    : Unbounded_String;
                                       Raw   : constant String      := Pir_Emit.Next_Reg (Ctx.E, "acd");
                                       Act64 : Unbounded_String;
                                       Exp64 : Unbounded_String;
                                       Neq   : constant String      := Pir_Emit.Next_Reg (Ctx.E, "acne");
                                    begin
                                       if FE.Byte_Offset = 0 then
                                          FP := To_Unbounded_String (Ptr_Reg);
                                       else
                                          declare
                                             OffP : constant String := Pir_Emit.Next_Reg (Ctx.E, "acfp");
                                          begin
                                             Pir_Emit.Emit_Inst (Ctx.E, OffP & " = ptr_add.i64 " & Ptr_Reg & ", " & Pir_Emit.Img (FE.Byte_Offset));
                                             FP := To_Unbounded_String (OffP);
                                          end;
                                       end if;
                                       Pir_Emit.Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & To_String (FP) & ", align " & Pir_Emit.Img (Aln));
                                       Act64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, SP, DTI.Is_Unsigned));
                                       if Node_Valid (Sel_N) and then Ctx.Dyn_Sub_Lo.Contains (Sel_N) then
                                          Exp64 := Ctx.Dyn_Sub_Lo.Element (Sel_N);
                                       elsif Ctx.Dyn_Sub_Lo.Contains (Assoc_N) then
                                          Exp64 := Ctx.Dyn_Sub_Lo.Element (Assoc_N);
                                       else
                                          declare
                                             EV : constant Expr_Val := Emit_Expr (Ctx, Expr_N, D_Type);
                                          begin
                                             Exp64 := To_Unbounded_String
                                               (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), DTI.Is_Unsigned));
                                          end;
                                       end if;
                                       Pir_Emit.Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (Act64) & ", " & To_String (Exp64));
                                       Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end loop;
                  end;
               end loop;
            end;
         end if;

         if not Pir_Emit.Is_Terminated (Ctx.E) then
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
         end if;
         Pir_Emit.Emit_Label (Ctx.E, Done_L);
      end;
   end Emit_Access_Constraint_Check;

   -- RM 4.6(51) & 4.7(4): Check record discriminants of Obj_Ptr against any discriminant
   -- constraint on target record subtype Dst_T (e.g. REC3(R), PRIV3(P), WOMAN'(TOM)).
   procedure Emit_Record_Disc_Check
     (Ctx     : in out Context;
      Obj_Ptr : String;
      Dst_T   : Node_Id)
   is
      Constr : Node_Id;
   begin
      if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E)
        or else not Node_Valid (Dst_T) or else Obj_Ptr'Length = 0
      then
         return;
      end if;

      Constr := Find_Record_Disc_Constraint (Dst_T);
      if not Node_Valid (Constr) then
         return;
      end if;

      declare
         CR         : constant Node_Rec := Get_Node (Constr);
         Full_R     : constant Node_Id  := Full_Type_Decl (Base_Type_Decl (Dst_T));
         Dummy_TI   : constant Type_Info := Get_Type_Info (Ctx, Full_R);
         pragma Unreferenced (Dummy_TI);
         Probe_R    : Node_Id := Full_R;
         Disc_Defs  : Node_Vecs.Vector;
         Disc_Types : Node_Vecs.Vector;
      begin
         if not Node_Valid (Full_R) then
            return;
         end if;
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Probe_R);
            declare
               PR : constant Node_Rec := Get_Node (Probe_R);
            begin
               if Node_Valid (PR.C1) and then Get_Node (PR.C1).Def_Kind = A_Known_Discriminant_Part then
                  declare
                     DL : constant List_Slice := Get_Node (PR.C1).L1;
                  begin
                     for I in 1 .. List_Length (DL) loop
                        declare
                           DS  : constant Node_Id  := List_Item (DL, I);
                           DSR : constant Node_Rec := Get_Node (DS);
                           DT  : constant Node_Id  := Resolve_Mark_Type (DSR.C1);
                        begin
                           for J in 1 .. List_Length (DSR.L1) loop
                              Disc_Defs.Append (List_Item (DSR.L1, J));
                              Disc_Types.Append (DT);
                           end loop;
                        end;
                     end loop;
                  end;
                  exit;
               elsif Node_Valid (PR.C2)
                 and then Get_Node (PR.C2).Def_Kind = A_Type_Definition
                 and then Get_Node (PR.C2).Type_Kind in A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                 and then Node_Valid (Get_Node (PR.C2).C1)
               then
                  declare
                     Sub : Node_Id := Get_Node (PR.C2).C1;
                  begin
                     if Get_Node (Sub).Def_Kind = A_Subtype_Indication and then Node_Valid (Get_Node (Sub).C1) then
                        Sub := Get_Node (Sub).C1;
                     end if;
                     declare
                        Nxt : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Resolve_Mark_Type (Sub)));
                     begin
                        exit when not Node_Valid (Nxt) or else Nxt = Probe_R;
                        Probe_R := Nxt;
                     end;
                  end;
               else
                  exit;
               end if;
            end;
         end loop;

         for K in 1 .. List_Length (CR.L1) loop
            declare
               Assoc_N : constant Node_Id  := List_Item (CR.L1, K);
               AR      : constant Node_Rec := Get_Node (Assoc_N);
               Expr_N  : constant Node_Id  :=
                 (if AR.Elem_Kind = An_Association then AR.C2 else Assoc_N);
               D_Idx   : Natural := 0;
            begin
               if AR.Elem_Kind = An_Association and then Node_Valid (AR.C1) then
                  declare
                     Want : constant String := To_Lower (Name_Text (Get_Node (AR.C1).Name));
                  begin
                     for DI in 1 .. Natural (Disc_Defs.Length) loop
                        if To_Lower (Name_Text (Get_Node (Disc_Defs.Element (DI)).Name)) = Want then
                           D_Idx := DI;
                           exit;
                        end if;
                     end loop;
                  end;
               elsif AR.Elem_Kind = An_Association and then List_Length (AR.L1) >= 1 then
                  declare
                     Want : constant String := To_Lower (Name_Text (Get_Node (List_Item (AR.L1, 1)).Name));
                  begin
                     for DI in 1 .. Natural (Disc_Defs.Length) loop
                        if To_Lower (Name_Text (Get_Node (Disc_Defs.Element (DI)).Name)) = Want then
                           D_Idx := DI;
                           exit;
                        end if;
                     end loop;
                  end;
               elsif K <= Natural (Disc_Defs.Length) then
                  D_Idx := K;
               end if;

               if D_Idx > 0 then
                  declare
                     D_Def  : constant Node_Id  := Disc_Defs.Element (D_Idx);
                     D_Type : constant Node_Id  := Disc_Types.Element (D_Idx);
                     FKey   : constant Unsigned_64 := Make_Pair_Key (Full_R, D_Def);
                  begin
                     if Ctx.Fields.Contains (FKey) then
                        declare
                           FE    : constant Field_Entry := Ctx.Fields.Element (FKey);
                           DTI   : constant Type_Info   := Get_Type_Info (Ctx, D_Type);
                           SP    : constant String      := Elem_Storage_Pir_Type (Ctx, DTI);
                           Aln   : constant Natural     := Natural'Max (1, Elem_Storage_Align (DTI));
                           FP    : Unbounded_String;
                           Raw   : constant String      := Pir_Emit.Next_Reg (Ctx.E, "rdc");
                           Act64 : Unbounded_String;
                           Exp64 : Unbounded_String;
                           Neq   : constant String      := Pir_Emit.Next_Reg (Ctx.E, "rdne");
                        begin
                           if FE.Byte_Offset = 0 then
                              FP := To_Unbounded_String (Obj_Ptr);
                           else
                              declare
                                 OffP : constant String := Pir_Emit.Next_Reg (Ctx.E, "rdfp");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, OffP & " = ptr_add.i64 " & Obj_Ptr & ", " & Pir_Emit.Img (FE.Byte_Offset));
                                 FP := To_Unbounded_String (OffP);
                              end;
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, Raw & " = load." & SP & " " & To_String (FP) & ", align " & Pir_Emit.Img (Aln));
                           Act64 := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, Raw, SP, DTI.Is_Unsigned));
                           if Ctx.Dyn_Sub_Lo.Contains (Assoc_N) then
                              Exp64 := Ctx.Dyn_Sub_Lo.Element (Assoc_N);
                           elsif Node_Valid (Expr_N) then
                              declare
                                 EV : constant Expr_Val := Emit_Expr (Ctx, Expr_N, D_Type);
                              begin
                                 Exp64 := To_Unbounded_String
                                   (Emit_Widen_To_I64 (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), DTI.Is_Unsigned));
                              end;
                           end if;
                           if Length (Exp64) > 0 then
                              Pir_Emit.Emit_Inst (Ctx.E, Neq & " = cmp_ne.i64 " & To_String (Act64) & ", " & To_String (Exp64));
                              Emit_Check_Fail_If (Ctx, Neq, Constraint_Error_Tag (Ctx));
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end loop;
      end;
   end Emit_Record_Disc_Check;

   function Emit_I128_Const_S64
     (Ctx    : in out Context;
      Val    : Integer_64;
      Prefix : String := "c128") return String
   is
      C64 : constant String := Emit_Int_Const (Ctx, Val, "i64", Prefix & "s");
      R   : constant String := Pir_Emit.Next_Reg (Ctx.E, Prefix);
   begin
      Pir_Emit.Emit_Inst (Ctx.E, R & " = sext.i128 " & C64);
      return R;
   end Emit_I128_Const_S64;

   -- Exact 128-bit integer rational scaling: round_or_trunc(Val128 * Num / Den) -> i64.
   -- Caller guarantees Num > 0, Den > 0.
   -- When Safe_Mul is False (e.g. Val128 is already a 128-bit product L64*R64 and Num > 1),
   -- guards/splits before multiplying by Num so intermediate products stay within signed i128.
   function Emit_Scale_I128_To_I64
     (Ctx             : in out Context;
      Val128          : String;
      Num             : Integer_64;
      Den             : Integer_64;
      Round_Half_Away : Boolean;
      Check_Overflow  : Boolean;
      Dst_Unsigned_64 : Boolean := False;
      Safe_Mul        : Boolean := True) return String
   is
      function Emit_Div_I128 (Dividend : String; Div_I64 : Integer_64) return String is
      begin
         if Div_I64 = 1 then
            return Dividend;
         end if;
         declare
            D128 : constant String := Emit_I128_Const_S64 (Ctx, Div_I64, "fden");
            Q    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxq");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Q & " = div_s.i128 " & Dividend & ", " & D128);
            if not Round_Half_Away then
               return Q;
            end if;
            declare
               Rem_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxr");
               Z128    : constant String := Emit_I128_Const_S64 (Ctx, 0, "fz");
               One128  : constant String := Emit_I128_Const_S64 (Ctx, 1, "fo");
               MOne128 : constant String := Emit_I128_Const_S64 (Ctx, -1, "fm");
               Is_Neg  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fn");
               Neg_Rem : constant String := Pir_Emit.Next_Reg (Ctx.E, "fnr");
               Abs_Rem : constant String := Pir_Emit.Next_Reg (Ctx.E, "far");
               Two_Rem : constant String := Pir_Emit.Next_Reg (Ctx.E, "f2r");
               Need_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "frd");
               Adj_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fap");
               Adj_N   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fan");
               Adj     : constant String := Pir_Emit.Next_Reg (Ctx.E, "faj");
               QR      : constant String := Pir_Emit.Next_Reg (Ctx.E, "fqr");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Rem_R   & " = rem_s.i128 " & Dividend & ", " & D128);
               Pir_Emit.Emit_Inst (Ctx.E, Is_Neg  & " = cmp_lt_s.i128 " & Dividend & ", " & Z128);
               Pir_Emit.Emit_Inst (Ctx.E, Neg_Rem & " = sub.i128 " & Z128 & ", " & Rem_R);
               Pir_Emit.Emit_Inst (Ctx.E, Abs_Rem & " = select.i128 " & Is_Neg & ", " & Neg_Rem & ", " & Rem_R);
               Pir_Emit.Emit_Inst (Ctx.E, Two_Rem & " = add.i128 " & Abs_Rem & ", " & Abs_Rem);
               Pir_Emit.Emit_Inst (Ctx.E, Need_R  & " = cmp_ge_s.i128 " & Two_Rem & ", " & D128);
               Pir_Emit.Emit_Inst (Ctx.E, Adj_P   & " = select.i128 " & Need_R & ", " & One128 & ", " & Z128);
               Pir_Emit.Emit_Inst (Ctx.E, Adj_N   & " = select.i128 " & Need_R & ", " & MOne128 & ", " & Z128);
               Pir_Emit.Emit_Inst (Ctx.E, Adj     & " = select.i128 " & Is_Neg & ", " & Adj_N & ", " & Adj_P);
               Pir_Emit.Emit_Inst (Ctx.E, QR      & " = add.i128 " & Q & ", " & Adj);
               return QR;
            end;
         end;
      end Emit_Div_I128;

      Q128 : Unbounded_String;
   begin
      if Num = 1 and then Den = 1 then
         Q128 := To_Unbounded_String (Val128);
      elsif Num = 1 then
         Q128 := To_Unbounded_String (Emit_Div_I128 (Val128, Den));
      elsif Safe_Mul or else Den = 1 then
         if not Safe_Mul and then Ctx.Enable_Checks and then Check_Overflow then
            declare
               Lo_Lim : constant String := Emit_I128_Const_S64 (Ctx, Integer_64'First / Num, "flm");
               Hi_Lim : constant String := Emit_I128_Const_S64 (Ctx, Integer_64'Last / Num, "fhm");
               Lo_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fml");
               Hi_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fmh");
               Bad    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fmb");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Lo_B & " = cmp_lt_s.i128 " & Val128 & ", " & Lo_Lim);
               Pir_Emit.Emit_Inst (Ctx.E, Hi_B & " = cmp_gt_s.i128 " & Val128 & ", " & Hi_Lim);
               Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Lo_B & ", " & Hi_B);
               Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
            end;
         end if;
         declare
            N128 : constant String := Emit_I128_Const_S64 (Ctx, Num, "fnum");
            Prod : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxp");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Prod & " = mul.i128 " & Val128 & ", " & N128);
            Q128 := To_Unbounded_String (Emit_Div_I128 (Prod, Den));
         end;
      else
         -- Split Val128 = Q1 * Den + R1 so R1 * Num never overflows i128
         declare
            D128 : constant String := Emit_I128_Const_S64 (Ctx, Den, "fden");
            N128 : constant String := Emit_I128_Const_S64 (Ctx, Num, "fnum");
            Q1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fq1");
            R1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fr1");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Q1 & " = div_s.i128 " & Val128 & ", " & D128);
            Pir_Emit.Emit_Inst (Ctx.E, R1 & " = rem_s.i128 " & Val128 & ", " & D128);
            if Ctx.Enable_Checks and then Check_Overflow then
               declare
                  Lo_Lim : constant String := Emit_I128_Const_S64 (Ctx, (Integer_64'First / Num) - 2, "fql");
                  Hi_Lim : constant String := Emit_I128_Const_S64 (Ctx, (Integer_64'Last / Num) + 2, "fqh");
                  Lo_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fbl");
                  Hi_B   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fbh");
                  Bad    : constant String := Pir_Emit.Next_Reg (Ctx.E, "fbb");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Lo_B & " = cmp_lt_s.i128 " & Q1 & ", " & Lo_Lim);
                  Pir_Emit.Emit_Inst (Ctx.E, Hi_B & " = cmp_gt_s.i128 " & Q1 & ", " & Hi_Lim);
                  Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Lo_B & ", " & Hi_B);
                  Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
               end;
            end if;
            declare
               Q1N : constant String := Pir_Emit.Next_Reg (Ctx.E, "fq1n");
               R1N : constant String := Pir_Emit.Next_Reg (Ctx.E, "fr1n");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Q1N & " = mul.i128 " & Q1 & ", " & N128);
               Pir_Emit.Emit_Inst (Ctx.E, R1N & " = mul.i128 " & R1 & ", " & N128);
               declare
                  Q2  : constant String := Emit_Div_I128 (R1N, Den);
                  Sum : constant String := Pir_Emit.Next_Reg (Ctx.E, "fqsum");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Sum & " = add.i128 " & Q1N & ", " & Q2);
                  Q128 := To_Unbounded_String (Sum);
               end;
            end;
         end;
      end if;

      if Ctx.Enable_Checks and then Check_Overflow then
         declare
            Lo128 : Unbounded_String;
            Hi128 : Unbounded_String;
            Lo_B  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxlo");
            Hi_B  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxhi");
            Bad   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxov");
         begin
            if Dst_Unsigned_64 then
               Lo128 := To_Unbounded_String (Emit_I128_Const_S64 (Ctx, 0, "u0"));
               declare
                  U64_Max : constant String := Emit_U64_Const (Ctx, Unsigned_64'Last, "i64", "umax");
                  U128    : constant String := Pir_Emit.Next_Reg (Ctx.E, "umx128");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, U128 & " = zext.i128 " & U64_Max);
                  Hi128 := To_Unbounded_String (U128);
               end;
            else
               Lo128 := To_Unbounded_String (Emit_I128_Const_S64 (Ctx, Integer_64'First, "smin"));
               Hi128 := To_Unbounded_String (Emit_I128_Const_S64 (Ctx, Integer_64'Last, "smax"));
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, Lo_B & " = cmp_lt_s.i128 " & To_String (Q128) & ", " & To_String (Lo128));
            Pir_Emit.Emit_Inst (Ctx.E, Hi_B & " = cmp_gt_s.i128 " & To_String (Q128) & ", " & To_String (Hi128));
            Pir_Emit.Emit_Inst (Ctx.E, Bad  & " = or.i8 " & Lo_B & ", " & Hi_B);
            Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
         end;
      end if;

      declare
         R64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fx64");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, R64 & " = trunc.i64 " & To_String (Q128));
         return R64;
      end;
   end Emit_Scale_I128_To_I64;

   function Emit_Typed_Scalar_Convert
     (Ctx         : in out Context;
      Val_Reg     : String;
      Src_Type    : Node_Id;
      Src_Pir     : String;
      Dst_Type    : Node_Id;
      Dst_Pir     : String;
      Check_Range : Boolean := True) return String
   is
      STI        : constant Type_Info := Get_Type_Info (Ctx, Src_Type);
      DTI        : constant Type_Info := Get_Type_Info (Ctx, Dst_Type);
      Src_Is_Flt : constant Boolean :=
        Src_Pir = "f32" or else Src_Pir = "f64";
      Dst_Is_Flt : constant Boolean :=
        Dst_Pir = "f32" or else Dst_Pir = "f64";

      -- Exact IEEE-754 f64 -> i64 round-to-nearest, half away from zero (RM 4.6(33)):
      -- Uses trunc(X) + exact fractional part F = X - trunc(X) so Pred(0.5) rounds to 0
      -- without double-rounding in (X + 0.5).
      function Emit_F64_To_I64_Round_Away
        (X_F64          : String;
         Check_Overflow : Boolean) return String
      is
         Tr     : Unbounded_String;
         Frac   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rfr");
         Half   : constant String := Emit_Float_Const (Ctx, 0.5, "f64", "rhf");
         NHalf  : constant String := Emit_Float_Const (Ctx, -0.5, "f64", "rnh");
         OneF   : constant String := Emit_Float_Const (Ctx, 1.0, "f64", "r1");
         NOneF  : constant String := Emit_Float_Const (Ctx, -1.0, "f64", "rn1");
         ZeroF  : constant String := Emit_Float_Const (Ctx, 0.0, "f64", "r0");
         Ge_H   : constant String := Pir_Emit.Next_Reg (Ctx.E, "rge");
         Le_NH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rle");
         Adj1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ra1");
         Adj    : constant String := Pir_Emit.Next_Reg (Ctx.E, "radj");
         Rnd    : constant String := Pir_Emit.Next_Reg (Ctx.E, "rrnd");
         I64R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ri64");
      begin
         Emit_Call_Or_Invoke (Ctx, "@__ada_f64_trunc", X_F64, "f64", Tr, Nounwind => True);
         Pir_Emit.Emit_Inst (Ctx.E, Frac & " = fsub.f64 " & X_F64 & ", " & To_String (Tr));
         Pir_Emit.Emit_Inst (Ctx.E, Ge_H & " = fcmp_oge.f64 " & Frac & ", " & Half);
         Pir_Emit.Emit_Inst (Ctx.E, Le_NH & " = fcmp_ole.f64 " & Frac & ", " & NHalf);
         Pir_Emit.Emit_Inst (Ctx.E, Adj1 & " = select.f64 " & Le_NH & ", " & NOneF & ", " & ZeroF);
         Pir_Emit.Emit_Inst (Ctx.E, Adj & " = select.f64 " & Ge_H & ", " & OneF & ", " & Adj1);
         Pir_Emit.Emit_Inst (Ctx.E, Rnd & " = fadd.f64 " & To_String (Tr) & ", " & Adj);
         if Ctx.Enable_Checks and then Check_Overflow then
            declare
               MinF : constant String := Emit_Float_Const (Ctx, -9.223372036854775808E+18, "f64", "rlo");
               MaxF : constant String := Emit_Float_Const (Ctx,  9.223372036854775808E+18, "f64", "rhi");
               CLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rcl");
               CHi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rch");
               Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rcb");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, CLo & " = fcmp_ult.f64 " & Rnd & ", " & MinF);
               Pir_Emit.Emit_Inst (Ctx.E, CHi & " = fcmp_uge.f64 " & Rnd & ", " & MaxF);
               Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & CLo & ", " & CHi);
               Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
            end;
         end if;
         Pir_Emit.Emit_Inst (Ctx.E, I64R & " = fptosi.i64 " & Rnd);
         return I64R;
      end Emit_F64_To_I64_Round_Away;
   begin
      if Val_Reg'Length = 0 or else Src_Pir'Length = 0 then
         return Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, Dst_Pir, DTI.Is_Unsigned);
      end if;

      -- Pointer <-> Pointer
      if Src_Pir = "ptr" and then Dst_Pir = "ptr" then
         if Check_Range and then Ctx.Enable_Checks then
            Emit_Access_Constraint_Check (Ctx, Val_Reg, Dst_Type);
         end if;
         return Val_Reg;
      elsif Src_Pir = "ptr" or else Dst_Pir = "ptr" then
         return Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, Dst_Pir, True);
      end if;

      -- Float -> Float
      if Src_Is_Flt and then Dst_Is_Flt then
         declare
            R : Unbounded_String := To_Unbounded_String (Val_Reg);
         begin
            if Src_Pir /= Dst_Pir then
               declare
                  CV : constant String := Pir_Emit.Next_Reg (Ctx.E, "fcv");
               begin
                  if Dst_Pir = "f64" then
                     Pir_Emit.Emit_Inst (Ctx.E, CV & " = fpext.f64 " & Val_Reg);
                  else
                     Pir_Emit.Emit_Inst (Ctx.E, CV & " = fptrunc.f32 " & Val_Reg);
                  end if;
                  R := To_Unbounded_String (CV);
               end;
            end if;
            if Check_Range then
               Emit_Range_Check (Ctx, To_String (R), Dst_Pir, Dst_Type);
            end if;
            return To_String (R);
         end;
      end if;

      -- Fixed -> Float
      if STI.Is_Fixed and then Dst_Is_Flt then
         declare
            I64 : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, False);
            F64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fx2f");
            Sm  : constant String := Emit_Float_Const (Ctx, Get_Fixed_Small_F64 (Ctx, Src_Type), "f64", "sm");
            P64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxm");
            Res : Unbounded_String := To_Unbounded_String (P64);
         begin
            Pir_Emit.Emit_Inst (Ctx.E, F64 & " = sitofp.f64 " & I64);
            Pir_Emit.Emit_Inst (Ctx.E, P64 & " = fmul.f64 " & F64 & ", " & Sm);
            if Dst_Pir = "f32" then
               declare
                  F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & P64);
                  Res := To_Unbounded_String (F32);
               end;
            end if;
            if Check_Range then
               Emit_Range_Check (Ctx, To_String (Res), Dst_Pir, Dst_Type);
            end if;
            return To_String (Res);
         end;
      end if;

      -- Float -> Fixed
      if Src_Is_Flt and then DTI.Is_Fixed then
         declare
            Is_Dec : constant Boolean := (Ctx.Sem /= null and then Is_Decimal_Fixed (Ctx.Sem.all, Dst_Type));
            F64 : Unbounded_String := To_Unbounded_String (Val_Reg);
            Inv : constant IEEE_Float_64 := 1.0 / Get_Fixed_Small_F64 (Ctx, Dst_Type);
            IC  : constant String := Emit_Float_Const (Ctx, Inv, "f64", "ism");
            Sc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsc");
            R64 : Unbounded_String;
         begin
            if Src_Pir = "f32" then
               declare
                  E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fe");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & Val_Reg);
                  F64 := To_Unbounded_String (E64);
               end;
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & To_String (F64) & ", " & IC);
            if Is_Dec then
               -- RM 4.6(32): conversion to decimal fixed-point truncates toward zero
               declare
                  Tr   : Unbounded_String;
                  I64R : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtr");
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_f64_trunc", Sc, "f64", Tr, Nounwind => True);
                  if Ctx.Enable_Checks and then Check_Range then
                     declare
                        MinF : constant String := Emit_Float_Const (Ctx, -9.223372036854775E+18, "f64", "dlo");
                        MaxF : constant String := Emit_Float_Const (Ctx,  9.223372036854775E+18, "f64", "dhi");
                        CLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dcl");
                        CHi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dch");
                        Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dcb");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, CLo & " = fcmp_ult.f64 " & To_String (Tr) & ", " & MinF);
                        Pir_Emit.Emit_Inst (Ctx.E, CHi & " = fcmp_uge.f64 " & To_String (Tr) & ", " & MaxF);
                        Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & CLo & ", " & CHi);
                        Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, I64R & " = fptosi.i64 " & To_String (Tr));
                  R64 := To_Unbounded_String (I64R);
               end;
            else
               R64 := To_Unbounded_String (Emit_F64_To_I64_Round_Away (Sc, Check_Range));
            end if;
            declare
               Res : constant String := Emit_Int_Convert (Ctx, To_String (R64), "i64", Dst_Pir, False);
            begin
               if Check_Range then
                  Emit_Range_Check (Ctx, Res, Dst_Pir, Dst_Type);
               end if;
               return Res;
            end;
         end;
      end if;

      -- Fixed -> Fixed
      if STI.Is_Fixed and then DTI.Is_Fixed then
         declare
            Is_Dec : constant Boolean := (Ctx.Sem /= null and then Is_Decimal_Fixed (Ctx.Sem.all, Dst_Type));
            Sm_SU  : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, Src_Type);
            Sm_DU  : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, Dst_Type);
            Rat_U  : constant A95_Univ.Univ_Real := A95_Univ."/" (Sm_SU, Sm_DU);
         begin
            if A95_Univ."=" (Sm_SU, Sm_DU) then
               declare
                  Res : constant String := Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, Dst_Pir, False);
               begin
                  if Check_Range then
                     Emit_Range_Check (Ctx, Res, Dst_Pir, Dst_Type);
                  end if;
                  return Res;
               end;
            elsif A95_Univ.Fits_I64 (Rat_U.Num) and then A95_Univ.Fits_I64 (Rat_U.Den)
              and then A95_Univ.To_I64 (Rat_U.Num) > 0 and then A95_Univ.To_I64 (Rat_U.Den) > 0
            then
               declare
                  I64   : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, False);
                  V128  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fx128");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, V128 & " = sext.i128 " & I64);
                  declare
                     R64 : constant String := Emit_Scale_I128_To_I64
                       (Ctx             => Ctx,
                        Val128          => V128,
                        Num             => A95_Univ.To_I64 (Rat_U.Num),
                        Den             => A95_Univ.To_I64 (Rat_U.Den),
                        Round_Half_Away => not Is_Dec,
                        Check_Overflow  => Check_Range);
                     Res : constant String := Emit_Int_Convert (Ctx, R64, "i64", Dst_Pir, False);
                  begin
                     if Check_Range then
                        Emit_Range_Check (Ctx, Res, Dst_Pir, Dst_Type);
                     end if;
                     return Res;
                  end;
               end;
            else
               declare
                  Sm_S : constant IEEE_Float_64 := A95_Univ.To_F64 (Sm_SU);
                  Sm_D : constant IEEE_Float_64 := A95_Univ.To_F64 (Sm_DU);
                  I64 : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, False);
                  F64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fx");
                  Rat : constant String := Emit_Float_Const (Ctx, Sm_S / Sm_D, "f64", "fr");
                  Sc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsc");
                  R64 : Unbounded_String;
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, F64 & " = sitofp.f64 " & I64);
                  Pir_Emit.Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & F64 & ", " & Rat);
                  if Is_Dec then
                     -- RM 4.6(32): conversion to decimal fixed-point truncates toward zero
                     declare
                        Tr   : Unbounded_String;
                        I64R : constant String := Pir_Emit.Next_Reg (Ctx.E, "dtr");
                     begin
                        Emit_Call_Or_Invoke (Ctx, "@__ada_f64_trunc", Sc, "f64", Tr, Nounwind => True);
                        if Ctx.Enable_Checks and then Check_Range then
                           declare
                              MinF : constant String := Emit_Float_Const (Ctx, -9.223372036854775E+18, "f64", "dlo");
                              MaxF : constant String := Emit_Float_Const (Ctx,  9.223372036854775E+18, "f64", "dhi");
                              CLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dcl");
                              CHi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dch");
                              Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "dcb");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, CLo & " = fcmp_ult.f64 " & To_String (Tr) & ", " & MinF);
                              Pir_Emit.Emit_Inst (Ctx.E, CHi & " = fcmp_uge.f64 " & To_String (Tr) & ", " & MaxF);
                              Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & CLo & ", " & CHi);
                              Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                           end;
                        end if;
                        Pir_Emit.Emit_Inst (Ctx.E, I64R & " = fptosi.i64 " & To_String (Tr));
                        R64 := To_Unbounded_String (I64R);
                     end;
                  else
                     R64 := To_Unbounded_String (Emit_F64_To_I64_Round_Away (Sc, Check_Range));
                  end if;
                  declare
                     Res : constant String := Emit_Int_Convert (Ctx, To_String (R64), "i64", Dst_Pir, False);
                  begin
                     if Check_Range then
                        Emit_Range_Check (Ctx, Res, Dst_Pir, Dst_Type);
                     end if;
                     return Res;
                  end;
               end;
            end if;
         end;
      end if;

      -- Int -> Fixed
      if not Src_Is_Flt and then not STI.Is_Fixed and then DTI.Is_Fixed then
         declare
            Is_Dec : constant Boolean := (Ctx.Sem /= null and then Is_Decimal_Fixed (Ctx.Sem.all, Dst_Type));
            Sm_DU  : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, Dst_Type);
            Inv_U  : constant A95_Univ.Univ_Real := A95_Univ."/" (A95_Univ.Real_One, Sm_DU);
            I64    : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, STI.Is_Unsigned);
         begin
            if A95_Univ.Fits_I64 (Inv_U.Num) and then A95_Univ.Fits_I64 (Inv_U.Den)
              and then A95_Univ.To_I64 (Inv_U.Num) > 0 and then A95_Univ.To_I64 (Inv_U.Den) > 0
            then
               declare
                  V128 : constant String := Pir_Emit.Next_Reg (Ctx.E, "i2x");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, V128 & " = " & (if STI.Is_Unsigned then "zext.i128 " else "sext.i128 ") & I64);
                  declare
                     R64 : constant String := Emit_Scale_I128_To_I64
                       (Ctx             => Ctx,
                        Val128          => V128,
                        Num             => A95_Univ.To_I64 (Inv_U.Num),
                        Den             => A95_Univ.To_I64 (Inv_U.Den),
                        Round_Half_Away => not Is_Dec,
                        Check_Overflow  => Check_Range);
                     Res : constant String := Emit_Int_Convert (Ctx, R64, "i64", Dst_Pir, False);
                  begin
                     if Check_Range then
                        Emit_Range_Check (Ctx, Res, Dst_Pir, Dst_Type);
                     end if;
                     return Res;
                  end;
               end;
            end if;
            declare
               F64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "i2f");
               Inv : constant String := Emit_Float_Const (Ctx, 1.0 / A95_Univ.To_F64 (Sm_DU), "f64", "ism");
               Sc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsc");
               R64 : Unbounded_String;
            begin
               Pir_Emit.Emit_Inst (Ctx.E, F64 & " = " & (if STI.Is_Unsigned then "uitofp.f64 " else "sitofp.f64 ") & I64);
               Pir_Emit.Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & F64 & ", " & Inv);
               R64 := To_Unbounded_String (Emit_F64_To_I64_Round_Away (Sc, Check_Range));
               declare
                  Res : constant String := Emit_Int_Convert (Ctx, To_String (R64), "i64", Dst_Pir, False);
               begin
                  if Check_Range then
                     Emit_Range_Check (Ctx, Res, Dst_Pir, Dst_Type);
                  end if;
                  return Res;
               end;
            end;
         end;
      end if;

      -- Fixed -> Int
      if STI.Is_Fixed and then not Dst_Is_Flt and then not DTI.Is_Fixed then
         declare
            Sm_SU : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, Src_Type);
            I64   : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, False);
         begin
            if A95_Univ.Fits_I64 (Sm_SU.Num) and then A95_Univ.Fits_I64 (Sm_SU.Den)
              and then A95_Univ.To_I64 (Sm_SU.Num) > 0 and then A95_Univ.To_I64 (Sm_SU.Den) > 0
            then
               declare
                  V128    : constant String := Pir_Emit.Next_Reg (Ctx.E, "x2i");
                  Dst_U64 : constant Boolean := DTI.Is_Unsigned and then Int_Bits_Of_Pir (Dst_Pir) = 64;
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, V128 & " = sext.i128 " & I64);
                  declare
                     R64 : constant String := Emit_Scale_I128_To_I64
                       (Ctx             => Ctx,
                        Val128          => V128,
                        Num             => A95_Univ.To_I64 (Sm_SU.Num),
                        Den             => A95_Univ.To_I64 (Sm_SU.Den),
                        Round_Half_Away => True,
                        Check_Overflow  => Check_Range,
                        Dst_Unsigned_64 => Dst_U64);
                  begin
                     if Check_Range then
                        Emit_Range_Check (Ctx, R64, "i64", Dst_Type);
                     end if;
                     return Emit_Int_Convert (Ctx, R64, "i64", Dst_Pir, DTI.Is_Unsigned);
                  end;
               end;
            end if;
            declare
               F64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fx");
               Sm  : constant String := Emit_Float_Const (Ctx, A95_Univ.To_F64 (Sm_SU), "f64", "sm");
               Sc  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fsc");
               R64 : Unbounded_String;
            begin
               Pir_Emit.Emit_Inst (Ctx.E, F64 & " = sitofp.f64 " & I64);
               Pir_Emit.Emit_Inst (Ctx.E, Sc & " = fmul.f64 " & F64 & ", " & Sm);
               R64 := To_Unbounded_String (Emit_F64_To_I64_Round_Away (Sc, Check_Range));
               if Check_Range then
                  Emit_Range_Check (Ctx, To_String (R64), "i64", Dst_Type);
               end if;
               return Emit_Int_Convert (Ctx, To_String (R64), "i64", Dst_Pir, DTI.Is_Unsigned);
            end;
         end;
      end if;

      -- Int/Mod/Enum -> Float
      if not Src_Is_Flt and then Dst_Is_Flt then
         declare
            R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "i2f");
            Op : constant String := (if STI.Is_Unsigned then "uitofp." else "sitofp.");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, R & " = " & Op & Dst_Pir & " " & Val_Reg);
            if Check_Range then
               Emit_Range_Check (Ctx, R, Dst_Pir, Dst_Type);
            end if;
            return R;
         end;
      end if;

      -- Float -> Int/Mod (RM 4.6(33): round to nearest, half away from zero)
      if Src_Is_Flt and then not Dst_Is_Flt then
         declare
            F64 : Unbounded_String := To_Unbounded_String (Val_Reg);
            R64 : Unbounded_String;
         begin
            if Src_Pir = "f32" then
               declare
                  E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fe");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & Val_Reg);
                  F64 := To_Unbounded_String (E64);
               end;
            end if;
            R64 := To_Unbounded_String (Emit_F64_To_I64_Round_Away (To_String (F64), Check_Range));
            if Check_Range then
               if DTI.Is_Modular then
                  declare
                     Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "mneg");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Neg & " = cmp_lt_s.i64 " & To_String (R64) & ", 0");
                     Emit_Check_Fail_If (Ctx, Neg, Constraint_Error_Tag (Ctx));
                  end;
               end if;
               Emit_Range_Check (Ctx, To_String (R64), "i64", Dst_Type);
            end if;
            return Emit_Int_Convert (Ctx, To_String (R64), "i64", Dst_Pir, DTI.Is_Unsigned);
         end;
      end if;

      -- Enum -> Enum with different representation codes (RM 13.4, 13.6)
      if Node_Valid (Src_Type) and then Node_Valid (Dst_Type)
        and then Is_Enumeration (Src_Type) and then Is_Enumeration (Dst_Type)
        and then Base_Type_Decl (Src_Type) /= Base_Type_Decl (Dst_Type)
        and then (STI.Has_Enum_Rep or else DTI.Has_Enum_Rep)
      then
         declare
            Pos_R : constant String :=
              (if STI.Has_Enum_Rep
               then Emit_Enum_Rep_To_Pos (Ctx, Val_Reg, Src_Pir, Src_Type)
               else Val_Reg);
            Rep_R : constant String :=
              (if DTI.Has_Enum_Rep
               then Emit_Enum_Pos_To_Rep (Ctx, Pos_R, Src_Pir, Dst_Type)
               else Emit_Int_Convert (Ctx, Pos_R, Src_Pir, Dst_Pir, DTI.Is_Unsigned));
         begin
            if Check_Range and then Ctx.Enable_Checks then
               Emit_Range_Check (Ctx, Rep_R, Dst_Pir, Dst_Type);
            end if;
            return Rep_R;
         end;
      end if;

      -- Int/Mod/Enum -> Int/Mod/Enum
      declare
         Src_Is_Uns : constant Boolean :=
           STI.Is_Unsigned and then Src_Pir = To_String (STI.Pir_Type);
      begin
         if Check_Range and then Ctx.Enable_Checks then
            if not Src_Is_Uns and then DTI.Is_Unsigned then
               -- Signed -> unsigned/modular: reject negative values first!
               declare
                  Neg : constant String := Pir_Emit.Next_Reg (Ctx.E, "sneg");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Neg & " = cmp_lt_s." & Src_Pir & " " & Val_Reg & ", 0");
                  Emit_Check_Fail_If (Ctx, Neg, Constraint_Error_Tag (Ctx));
               end;
               Emit_Range_Check (Ctx, Val_Reg, Src_Pir, Dst_Type);
            elsif Src_Is_Uns and then not DTI.Is_Unsigned then
               -- Unsigned/modular -> signed (e.g. S8 (U8'(200))): zero-extend before signed range check!
               if Src_Pir = "i64" then
                  declare
                     HiBit : constant String := Pir_Emit.Next_Reg (Ctx.E, "uovf");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, HiBit & " = cmp_lt_s.i64 " & Val_Reg & ", 0");
                     Emit_Check_Fail_If (Ctx, HiBit, Constraint_Error_Tag (Ctx));
                  end;
                  Emit_Range_Check (Ctx, Val_Reg, "i64", Dst_Type);
               else
                  declare
                     Val64 : constant String := Emit_Widen_To_I64 (Ctx, Val_Reg, Src_Pir, True);
                  begin
                     Emit_Range_Check (Ctx, Val64, "i64", Dst_Type);
                  end;
               end if;
            else
               -- Same signedness: range check BEFORE narrowing so out-of-range high bits aren't lost
               Emit_Range_Check (Ctx, Val_Reg, Src_Pir, Dst_Type);
            end if;
         end if;

         return Emit_Int_Convert (Ctx, Val_Reg, Src_Pir, Dst_Pir, Src_Is_Uns);
      end;
   end Emit_Typed_Scalar_Convert;

   -- =========================================================================
   -- Discrete Ranges & Type Bounds
   -- =========================================================================

   procedure Emit_Type_Bounds
     (Ctx      : in out Context;
      T        : Node_Id;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String)
   is
      TI : Type_Info;
   begin
      Pir_Ty   := To_Unbounded_String ("i32");
      Low_Reg  := Null_Unbounded_String;
      High_Reg := Null_Unbounded_String;

      if not Node_Valid (T) then
         return;
      end if;

      TI := Get_Type_Info (Ctx, T);
      if TI.Kind /= TK_Scalar then
         return;
      end if;
      Pir_Ty := TI.Pir_Type;

      -- 0. Check elaborated dynamic scalar subtype bounds (captured at subtype elaboration time!)
      if Ctx.Dyn_Sub_Lo.Contains (T) and then Ctx.Dyn_Sub_Hi.Contains (T) then
         Low_Reg  := Ctx.Dyn_Sub_Lo.Element (T);
         High_Reg := Ctx.Dyn_Sub_Hi.Element (T);
         return;
      end if;

      -- 1. Check semantic static bounds first (covers subtypes & full types!)
      if Ctx.Sem /= null and then Has_Sem (T) then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, T);
            PT : constant String := To_String (TI.Pir_Type);
         begin
            if SI.Has_Static_Lo and then SI.Has_Static_Hi then
               if TI.Is_Float
                 and then SI.Static_Lo.Kind = A95_Univ.SV_Real
                 and then SI.Static_Hi.Kind = A95_Univ.SV_Real
               then
                  Low_Reg  := To_Unbounded_String (Emit_Float_Const (Ctx, A95_Univ.To_F64 (SI.Static_Lo.Real_Val), PT, "flo"));
                  High_Reg := To_Unbounded_String (Emit_Float_Const (Ctx, A95_Univ.To_F64 (SI.Static_Hi.Real_Val), PT, "fhi"));
                  return;
               elsif TI.Is_Fixed
                 and then SI.Static_Lo.Kind = A95_Univ.SV_Real
                 and then SI.Static_Hi.Kind = A95_Univ.SV_Real
               then
                  declare
                     Bits   : constant Natural := Int_Bits_Of_Pir (PT);
                     Lo_V   : Integer_64 := 0;
                     Hi_V   : Integer_64 := 0;
                     Lo_Fit : Boolean := False;
                     Hi_Fit : Boolean := False;
                  begin
                     Scale_Fixed_Real_To_I64 (Ctx, SI.Static_Lo.Real_Val, T, Bits, Lo_V, Lo_Fit);
                     Scale_Fixed_Real_To_I64 (Ctx, SI.Static_Hi.Real_Val, T, Bits, Hi_V, Hi_Fit);
                     if not Lo_Fit then
                        Lo_V := (if A95_Univ.Is_Neg (SI.Static_Lo.Real_Val)
                                 then Signed_Min_For_Bits (Bits) else Signed_Max_For_Bits (Bits));
                     end if;
                     if not Hi_Fit then
                        Hi_V := (if A95_Univ.Is_Neg (SI.Static_Hi.Real_Val)
                                 then Signed_Min_For_Bits (Bits) else Signed_Max_For_Bits (Bits));
                     end if;
                     Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, Lo_V, PT, "xlo"));
                     High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Hi_V, PT, "xhi"));
                     return;
                  end;
               elsif SI.Static_Lo.Kind = A95_Univ.SV_Enum
                 and then SI.Static_Hi.Kind = A95_Univ.SV_Enum
               then
                  declare
                     Lo_V : Integer_64 := Lookup_Enum_Rep_By_Pos (Ctx, T, SI.Static_Lo.Enum_Pos);
                     Hi_V : Integer_64 := Lookup_Enum_Rep_By_Pos (Ctx, T, SI.Static_Hi.Enum_Pos);
                     BT   : constant Node_Id := Root_Type_Decl (Base_Type_Decl (T));
                  begin
                     if Lo_V = SI.Static_Lo.Enum_Pos and then Hi_V = SI.Static_Hi.Enum_Pos
                       and then Node_Valid (BT) and then Node_Valid (Get_Node (BT).C2)
                       and then Get_Node (Get_Node (BT).C2).Type_Kind = An_Enumeration_Type_Definition
                     then
                        declare
                           Lits : constant List_Slice := Get_Node (Get_Node (BT).C2).L1;
                           Cnt  : constant Natural := List_Length (Lits);
                        begin
                           if Lo_V >= 0 and then Natural (Lo_V) + 1 <= Cnt then
                              Lo_V := Lookup_Enum_Rep_For_Type (Ctx, T, List_Item (Lits, Natural (Lo_V) + 1));
                           end if;
                           if Hi_V >= 0 and then Natural (Hi_V) + 1 <= Cnt then
                              Hi_V := Lookup_Enum_Rep_For_Type (Ctx, T, List_Item (Lits, Natural (Hi_V) + 1));
                           end if;
                        end;
                     end if;
                     Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, Lo_V, PT, "elo"));
                     High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Hi_V, PT, "ehi"));
                  end;
                  return;
               elsif SI.Static_Lo.Kind = A95_Univ.SV_Int
                 and then SI.Static_Hi.Kind = A95_Univ.SV_Int
               then
                  if TI.Is_Unsigned and then A95_Univ.Fits_U64 (SI.Static_Lo.Int_Val)
                    and then A95_Univ.Fits_U64 (SI.Static_Hi.Int_Val)
                  then
                     Low_Reg  := To_Unbounded_String (Emit_U64_Const (Ctx, A95_Univ.To_U64 (SI.Static_Lo.Int_Val), PT, "ulo"));
                     High_Reg := To_Unbounded_String (Emit_U64_Const (Ctx, A95_Univ.To_U64 (SI.Static_Hi.Int_Val), PT, "uhi"));
                     return;
                  elsif A95_Univ.Fits_I64 (SI.Static_Lo.Int_Val)
                    and then A95_Univ.Fits_I64 (SI.Static_Hi.Int_Val)
                  then
                     Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (SI.Static_Lo.Int_Val), PT, "slo"));
                     High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (SI.Static_Hi.Int_Val), PT, "shi"));
                     return;
                  end if;
               end if;
            end if;
         end;
      end if;

      -- 2. Check dynamic subtype range constraint (subtype declaration or anonymous subtype indication)
      declare
         R  : constant Node_Rec := Get_Node (T);
         PT : constant String := To_String (TI.Pir_Type);
      begin
         if (R.Elem_Kind = A_Declaration and then R.Decl_Kind = A_Subtype_Declaration
             and then Node_Valid (R.C2)
             and then Get_Node (R.C2).Def_Kind = A_Subtype_Indication)
           or else (R.Elem_Kind = A_Definition and then R.Def_Kind = A_Subtype_Indication)
         then
            declare
               Ind    : constant Node_Rec :=
                 (if R.Elem_Kind = A_Definition then R else Get_Node (R.C2));
               Constr : constant Node_Id := Ind.C2;
            begin
               if Node_Valid (Constr) then
                  declare
                     RTy : Unbounded_String;
                     RLo : Unbounded_String;
                     RHi : Unbounded_String;
                  begin
                     Emit_Discrete_Range (Ctx, Constr, RTy, RLo, RHi);
                     if Length (RLo) > 0 and then Length (RHi) > 0 then
                        if TI.Is_Float then
                           Low_Reg  := RLo;
                           High_Reg := RHi;
                        else
                           Low_Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RLo), To_String (RTy), PT, TI.Is_Unsigned));
                           High_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RHi), To_String (RTy), PT, TI.Is_Unsigned));
                        end if;
                        return;
                     end if;
                  end;
               else
                  declare
                     Par_T : constant Node_Id := Resolve_Mark_Type (Ind.C1);
                  begin
                     if Node_Valid (Par_T) and then Par_T /= T then
                        Emit_Type_Bounds (Ctx, Par_T, Pir_Ty, Low_Reg, High_Reg);
                        return;
                     end if;
                  end;
               end if;
            end;
         end if;

         -- 3. Predefined Standard subtypes / types
         if Ctx.Sem /= null then
            declare
               Std : Std_Env renames Ctx.Sem.Std;
            begin
               if T = Std.Boolean_Decl then
                  Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "blo"));
                  High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 1, PT, "bhi"));
                  return;
               elsif T = Std.Character_Decl then
                  Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "clo"));
                  High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 255, PT, "chi"));
                  return;
               elsif T = Std.Wide_Char_Decl then
                  Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "wlo"));
                  High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 65535, PT, "whi"));
                  return;
               elsif T = Std.Natural_Decl then
                  Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "nlo"));
                  High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 2_147_483_647, PT, "nhi"));
                  return;
               elsif T = Std.Positive_Decl then
                  Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, 1, PT, "plo"));
                  High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 2_147_483_647, PT, "phi"));
                  return;
               end if;
            end;
         end if;

         -- 4. Full type definition bounds
         declare
            Full_T : constant Node_Id := Full_Type_Decl (T);
            FR     : constant Node_Rec := (if Node_Valid (Full_T) then Get_Node (Full_T) else R);
            TDef   : constant Node_Id := FR.C2;
         begin
            if Node_Valid (TDef) and then Get_Node (TDef).Def_Kind = A_Type_Definition then
               declare
                  TDR : constant Node_Rec := Get_Node (TDef);
               begin
                  case TDR.Type_Kind is
                     when A_Modular_Type_Definition =>
                        Low_Reg := To_Unbounded_String (Emit_U64_Const (Ctx, 0, PT, "mlo"));
                        if TI.Modulus_U64 = 0 then
                           High_Reg := To_Unbounded_String (Emit_U64_Const (Ctx, Unsigned_64'Last, PT, "mhi"));
                        else
                           High_Reg := To_Unbounded_String (Emit_U64_Const (Ctx, TI.Modulus_U64 - 1, PT, "mhi"));
                        end if;
                        return;

                     when An_Enumeration_Type_Definition =>
                        declare
                           N    : constant Natural := List_Length (TDR.L1);
                           Lo_V : constant Integer_64 :=
                             (if N > 0 then Lookup_Enum_Rep_For_Type (Ctx, T, List_Item (TDR.L1, 1)) else 0);
                           Hi_V : constant Integer_64 :=
                             (if N > 0 then Lookup_Enum_Rep_For_Type (Ctx, T, List_Item (TDR.L1, N)) else 0);
                        begin
                           Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, Lo_V, PT, "elo"));
                           High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Hi_V, PT, "ehi"));
                           return;
                        end;

                     when A_Signed_Integer_Type_Definition =>
                        if Node_Valid (TDR.C1) then
                           declare
                              RTy : Unbounded_String;
                              RLo : Unbounded_String;
                              RHi : Unbounded_String;
                           begin
                              Emit_Discrete_Range (Ctx, TDR.C1, RTy, RLo, RHi);
                              if Length (RLo) > 0 and then Length (RHi) > 0 then
                                 Low_Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RLo), To_String (RTy), PT, False));
                                 High_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RHi), To_String (RTy), PT, False));
                                 return;
                              end if;
                           end;
                        end if;

                     when A_Floating_Point_Definition =>
                        if PT = "f32" then
                           Low_Reg  := To_Unbounded_String (Emit_Float_Const (Ctx, -3.402823466E+38, "f32", "flo"));
                           High_Reg := To_Unbounded_String (Emit_Float_Const (Ctx,  3.402823466E+38, "f32", "fhi"));
                        else
                           Low_Reg  := To_Unbounded_String (Emit_Float_Const (Ctx, -1.7976931348623157E+308, "f64", "flo"));
                           High_Reg := To_Unbounded_String (Emit_Float_Const (Ctx,  1.7976931348623157E+308, "f64", "fhi"));
                        end if;
                        return;

                     when A_Derived_Type_Definition =>
                        if Is_Enumeration (T) and then TI.Has_Enum_Rep then
                           declare
                              Root_T : constant Node_Id := Root_Type_Decl (T);
                              RTDef  : constant Node_Id :=
                                (if Node_Valid (Root_T) then Get_Node (Root_T).C2 else Nil_Node_Id);
                           begin
                              if Node_Valid (RTDef)
                                and then Get_Node (RTDef).Def_Kind = A_Type_Definition
                                and then Get_Node (RTDef).Type_Kind = An_Enumeration_Type_Definition
                              then
                                 declare
                                    N    : constant Natural := List_Length (Get_Node (RTDef).L1);
                                    Lo_V : constant Integer_64 :=
                                      (if N > 0 then Lookup_Enum_Rep_By_Pos (Ctx, T, 0) else 0);
                                    Hi_V : constant Integer_64 :=
                                      (if N > 0 then Lookup_Enum_Rep_By_Pos (Ctx, T, Integer_64 (N - 1)) else 0);
                                 begin
                                    Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, Lo_V, PT, "elo"));
                                    High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Hi_V, PT, "ehi"));
                                    return;
                                 end;
                              end if;
                           end;
                        end if;
                        declare
                           Par_Sub : constant Node_Id := TDR.C1;
                        begin
                           if Node_Valid (Par_Sub)
                             and then Get_Node (Par_Sub).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (Par_Sub).C2)
                           then
                              declare
                                 Constr  : constant Node_Id := Get_Node (Par_Sub).C2;
                                 CK      : constant Asis.Constraint_Kinds := Get_Node (Constr).Constraint_Kind;
                                 Rng_Con : Node_Id := Nil_Node_Id;
                              begin
                                 if CK in A_Simple_Expression_Range | A_Range_Attribute_Reference then
                                    Rng_Con := Constr;
                                 elsif CK in A_Digits_Constraint | A_Delta_Constraint
                                   and then Node_Valid (Get_Node (Constr).C2)
                                   and then Get_Node (Get_Node (Constr).C2).Constraint_Kind in
                                     A_Simple_Expression_Range | A_Range_Attribute_Reference
                                 then
                                    Rng_Con := Get_Node (Constr).C2;
                                 end if;
                                 if Node_Valid (Rng_Con) then
                                    if TI.Is_Float and then Get_Node (Rng_Con).Constraint_Kind = A_Simple_Expression_Range then
                                       declare
                                          Rng   : constant Node_Rec := Get_Node (Rng_Con);
                                          Par_T : constant Node_Id  := Resolve_Mark_Type (Get_Node (Par_Sub).C1);
                                          LV    : constant Expr_Val := Emit_Expr (Ctx, Rng.C1, Par_T);
                                          HV    : constant Expr_Val := Emit_Expr (Ctx, Rng.C2, Par_T);
                                       begin
                                          Low_Reg  := To_Unbounded_String
                                            (Emit_Typed_Scalar_Convert (Ctx, To_String (LV.Reg), LV.Ada_Type, To_String (LV.Pir_Type),
                                               Par_T, PT, Check_Range => False));
                                          High_Reg := To_Unbounded_String
                                            (Emit_Typed_Scalar_Convert (Ctx, To_String (HV.Reg), HV.Ada_Type, To_String (HV.Pir_Type),
                                               Par_T, PT, Check_Range => False));
                                          return;
                                       end;
                                    else
                                       declare
                                          RTy, RLo, RHi : Unbounded_String;
                                       begin
                                          Emit_Discrete_Range (Ctx, Rng_Con, RTy, RLo, RHi);
                                          if Length (RLo) > 0 and then Length (RHi) > 0 then
                                             Low_Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RLo), To_String (RTy), PT, TI.Is_Unsigned));
                                             High_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RHi), To_String (RTy), PT, TI.Is_Unsigned));
                                             return;
                                          end if;
                                       end;
                                    end if;
                                 end if;
                              end;
                           end if;
                           declare
                              Par_T : constant Node_Id := Resolve_Mark_Type (Par_Sub);
                           begin
                              if Node_Valid (Par_T) and then Par_T /= Full_T then
                                 Emit_Type_Bounds (Ctx, Par_T, Pir_Ty, Low_Reg, High_Reg);
                                 return;
                              end if;
                           end;
                        end;

                     when others =>
                        null;
                  end case;
               end;
            end if;
         end;

         -- Fallback: full machine integer range of PT
         if not TI.Is_Float then
            declare
               Bits : constant Natural := Int_Bits_Of_Pir (PT);
            begin
               if TI.Is_Unsigned then
                  Low_Reg := To_Unbounded_String (Emit_U64_Const (Ctx, 0, PT, "lo"));
                  if Bits >= 64 then
                     High_Reg := To_Unbounded_String (Emit_U64_Const (Ctx, Unsigned_64'Last, PT, "hi"));
                  else
                     High_Reg := To_Unbounded_String (Emit_U64_Const (Ctx, Shift_Left (Unsigned_64 (1), Bits) - 1, PT, "hi"));
                  end if;
               else
                  Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, Signed_Min_For_Bits (Bits), PT, "lo"));
                  High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, Signed_Max_For_Bits (Bits), PT, "hi"));
               end if;
            end;
         end if;
      end;
   end Emit_Type_Bounds;

   function Try_Fold_Univ_Int
     (Ctx   : Context;
      N     : Node_Id;
      Val   : out A95_Univ.Big_Int;
      Depth : Natural := 0) return Boolean;

   procedure Emit_Discrete_Range
     (Ctx      : in out Context;
      Rng_Node : Node_Id;
      Pir_Ty   : out Unbounded_String;
      Low_Reg  : out Unbounded_String;
      High_Reg : out Unbounded_String)
   is
      R : Node_Rec;

      procedure Emit_Range_Attr (Attr : Node_Id) is
         AR  : constant Node_Rec := Get_Node (Attr);
         Pfx : constant Node_Id := AR.C1;
         Dim : Positive := 1;
      begin
         if List_Length (AR.L1) >= 1 then
            declare
               DItem : constant Node_Id := List_Item (AR.L1, 1);
               DNode : constant Node_Id :=
                 (if Get_Node (DItem).Elem_Kind = An_Association and then Node_Valid (Get_Node (DItem).C2)
                  then Get_Node (DItem).C2
                  else DItem);
               BI    : A95_Univ.Big_Int;
            begin
               if Try_Fold_Univ_Int (Ctx, DNode, BI) and then A95_Univ.Fits_I64 (BI) then
                  Dim := Positive (Integer_64'Max (1, A95_Univ.To_I64 (BI)));
               elsif Ctx.Sem /= null and then Has_Sem (DNode) then
                  declare
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, DNode);
                  begin
                     if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Int
                       and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val)
                     then
                        Dim := Positive (Integer_64'Max (1, A95_Univ.To_I64 (SI.Static_Val.Int_Val)));
                     end if;
                  end;
               else
                  declare
                     Ok : Boolean;
                  begin
                     A95_Univ.Parse_Ada_Int (Name_Text (Get_Node (DNode).Name), BI, Ok);
                     if Ok and then A95_Univ.Fits_I64 (BI) then
                        Dim := Positive (Integer_64'Max (1, A95_Univ.To_I64 (BI)));
                     end if;
                  end;
               end if;
            end;
         end if;

         -- Check whether Pfx is a type or an array object
         declare
            PT : constant Node_Id := Resolve_Mark_Type (Pfx);
         begin
            if Node_Valid (PT) and then Get_Node (PT).Elem_Kind = A_Declaration
              and then Get_Node (PT).Decl_Kind in Asis.A_Type_Declaration | A_Subtype_Declaration
            then
               declare
                  PTI : constant Type_Info := Get_Type_Info (Ctx, PT);
               begin
                  if PTI.Kind = TK_Scalar and then not Is_Access (PT) then
                     Emit_Type_Bounds (Ctx, PT, Pir_Ty, Low_Reg, High_Reg);
                     return;
                  elsif PTI.Kind = TK_Constrained_Array and then Dim <= PTI.NDims then
                     declare
                        Idx_T  : constant Node_Id :=
                          (if Node_Valid (PTI.Dims (Dim).Idx_Type) then PTI.Dims (Dim).Idx_Type
                           else Array_Index_Type (PT, Dim));
                        Idx_TI : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
                        IPT    : constant String :=
                          (if Idx_TI.Kind = TK_Scalar and then not Is_Access (Idx_T) and then Length (Idx_TI.Pir_Type) > 0
                           then To_String (Idx_TI.Pir_Type)
                           else "i64");
                     begin
                        Pir_Ty := To_Unbounded_String (IPT);
                        if PTI.Dims (Dim).Is_Static then
                           if Idx_TI.Has_Enum_Rep then
                              declare
                                 Lo64 : constant String := Emit_Int_Const (Ctx, PTI.Dims (Dim).First, "i64", "rlo");
                                 Hi64 : constant String := Emit_Int_Const (Ctx, PTI.Dims (Dim).Last, "i64", "rhi");
                              begin
                                 Low_Reg  := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, Lo64, "i64", Idx_T));
                                 High_Reg := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, Hi64, "i64", Idx_T));
                              end;
                           else
                              Low_Reg  := To_Unbounded_String (Emit_Int_Const (Ctx, PTI.Dims (Dim).First, IPT, "rlo"));
                              High_Reg := To_Unbounded_String (Emit_Int_Const (Ctx, PTI.Dims (Dim).Last, IPT, "rhi"));
                           end if;
                        else
                           -- Dynamically-constrained array subtype/type (e.g. type T is new Parent (Ident_Int(5)..Ident_Int(7)))
                           declare
                              Dummy    : Expr_Val;
                              F64, L64 : Unbounded_String;
                           begin
                              Dummy.Ada_Type := PT;
                              Dummy.NDims    := PTI.NDims;
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Dummy, Dim, F64, L64);
                              if Idx_TI.Has_Enum_Rep then
                                 Low_Reg  := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, To_String (F64), "i64", Idx_T));
                                 High_Reg := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, To_String (L64), "i64", Idx_T));
                              else
                                 Low_Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F64), "i64", IPT, Idx_TI.Is_Unsigned));
                                 High_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L64), "i64", IPT, Idx_TI.Is_Unsigned));
                              end if;
                           end;
                        end if;
                     end;
                     return;
                  end if;
               end;
            end if;
         end;

         -- Array object prefix: evaluate array (with implicit deref/unpack for access-to-array)
         declare
            Pfx_T : constant Node_Id := Get_Node (Pfx).Sem_Type;
            Arr_T : constant Node_Id :=
              (if Node_Valid (Pfx_T) and then Is_Access (Pfx_T) then Designated_Type (Pfx_T) else Pfx_T);
            Arr   : Expr_Val;
            F64   : Unbounded_String;
            L64   : Unbounded_String;
         begin
            if Node_Valid (Pfx_T) and then Is_Access (Pfx_T) then
               declare
                  Ptr_V  : constant Expr_Val := Emit_Expr (Ctx, Pfx);
                  Des_T  : constant Node_Id := Designated_Type (Pfx_T);
                  Des_TI : constant Type_Info := Get_Type_Info (Ctx, Des_T);
               begin
                  Emit_Null_Check (Ctx, To_String (Ptr_V.Reg));
                  if Des_TI.Kind = TK_Unconstrained_Array
                    or else (Node_Valid (Des_T) and then Is_Unconstrained (Des_T) and then Is_Array (Des_T))
                    or else (Des_TI.Kind = TK_Constrained_Array and then Des_TI.Is_Dynamic)
                  then
                     A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, To_String (Ptr_V.Reg), Des_T, Arr);
                  else
                     Arr.Kind     := EK_Addr;
                     Arr.Reg      := Ptr_V.Reg;
                     Arr.Pir_Type := To_Unbounded_String ("ptr");
                     Arr.Ada_Type := Des_T;
                     Arr.Align    := Natural'Max (1, Des_TI.Align);
                     Arr.NDims    := Des_TI.NDims;
                  end if;
               end;
            else
               Arr := Emit_Expr (Ctx, Pfx);
            end if;
            A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Arr, Dim, F64, L64);
            declare
               Idx_T  : constant Node_Id :=
                 (if Node_Valid (Arr_T) then Array_Index_Type (Arr_T, Dim)
                  elsif Node_Valid (Arr.Ada_Type) then Array_Index_Type (Arr.Ada_Type, Dim)
                  else Nil_Node_Id);
               Idx_TI : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
               IPT    : constant String :=
                 (if Idx_TI.Kind = TK_Scalar and then not Is_Access (Idx_T) and then Length (Idx_TI.Pir_Type) > 0
                  then To_String (Idx_TI.Pir_Type)
                  else "i64");
            begin
               Pir_Ty := To_Unbounded_String (IPT);
               if Idx_TI.Has_Enum_Rep then
                  Low_Reg  := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, To_String (F64), "i64", Idx_T));
                  High_Reg := To_Unbounded_String (Emit_Enum_Pos_To_Rep (Ctx, To_String (L64), "i64", Idx_T));
               else
                  Low_Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (F64), "i64", IPT, Idx_TI.Is_Unsigned));
                  High_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (L64), "i64", IPT, Idx_TI.Is_Unsigned));
               end if;
            end;
         end;
      end Emit_Range_Attr;

   begin
      Pir_Ty   := To_Unbounded_String ("i32");
      Low_Reg  := Null_Unbounded_String;
      High_Reg := Null_Unbounded_String;

      if not Node_Valid (Rng_Node) then
         return;
      end if;
      R := Get_Node (Rng_Node);

      if R.Elem_Kind = An_Expression and then R.Expr_Kind = An_Attribute_Reference
        and then R.Attr_Kind = A_Range_Attribute
      then
         Emit_Range_Attr (Rng_Node);
         return;
      end if;

      if R.Elem_Kind = A_Definition then
         if (R.Def_Kind = A_Constraint and then R.Constraint_Kind = A_Simple_Expression_Range)
           or else (R.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                    and then R.Disc_Range_Kind = A_Discrete_Simple_Expression_Range)
         then
            declare
               RT  : constant Node_Id := R.Sem_Type;
               LV  : constant Expr_Val := Emit_Expr (Ctx, R.C1, RT);
               HV  : constant Expr_Val := Emit_Expr (Ctx, R.C2, RT);
               CT  : constant Node_Id := Pick_Type (Ctx, RT, LV.Ada_Type);
               CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
               PT  : constant String :=
                 (if CTI.Kind = TK_Scalar and then Length (CTI.Pir_Type) > 0
                  then To_String (CTI.Pir_Type)
                  elsif Length (LV.Pir_Type) > 0
                  then To_String (LV.Pir_Type)
                  else "i32");
            begin
               Pir_Ty := To_Unbounded_String (PT);
               if CTI.Is_Float then
                  Low_Reg  := To_Unbounded_String (Emit_Typed_Scalar_Convert (Ctx, To_String (LV.Reg), LV.Ada_Type, To_String (LV.Pir_Type), CT, PT, False));
                  High_Reg := To_Unbounded_String (Emit_Typed_Scalar_Convert (Ctx, To_String (HV.Reg), HV.Ada_Type, To_String (HV.Pir_Type), CT, PT, False));
               else
                  Low_Reg  := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), PT, CTI.Is_Unsigned));
                  High_Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (HV.Reg), To_String (HV.Pir_Type), PT, CTI.Is_Unsigned));
               end if;
               return;
            end;
         elsif (R.Def_Kind = A_Constraint and then R.Constraint_Kind = A_Range_Attribute_Reference)
           or else (R.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                    and then R.Disc_Range_Kind = A_Discrete_Range_Attribute_Reference)
         then
            if Node_Valid (R.C3) then
               Emit_Range_Attr (R.C3);
               return;
            end if;
         elsif R.Def_Kind = A_Subtype_Indication
           or else (R.Def_Kind in A_Discrete_Range | A_Discrete_Subtype_Definition
                    and then R.Disc_Range_Kind = A_Discrete_Subtype_Indication)
         then
            if Node_Valid (R.C2) then
               Emit_Discrete_Range (Ctx, R.C2, Pir_Ty, Low_Reg, High_Reg);
               -- RM 3.5(4) / RM 3.2.2(11): A non-null discrete_subtype_indication range
               -- must lie within the bounds of its subtype_mark (raises Constraint_Error).
               if Ctx.Enable_Checks
                 and then not Pir_Emit.Is_Terminated (Ctx.E)
                 and then Node_Valid (R.C1)
                 and then Length (Low_Reg) > 0
                 and then Length (High_Reg) > 0
               then
                  declare
                     MT : constant Node_Id := Resolve_Mark_Type (R.C1);
                  begin
                     if Node_Valid (MT) then
                        declare
                           MTI : constant Type_Info := Get_Type_Info (Ctx, MT);
                        begin
                           if MTI.Kind = TK_Scalar
                             and then not Is_Access (MT)
                             and then not MTI.Is_Float
                           then
                              declare
                                 MPir, MLo, MHi : Unbounded_String;
                              begin
                                 Emit_Type_Bounds (Ctx, MT, MPir, MLo, MHi);
                                 if Length (MLo) > 0 and then Length (MHi) > 0 then
                                    declare
                                       Is_U   : constant Boolean := MTI.Is_Unsigned or else MTI.Is_Modular;
                                       Eff_U  : constant Boolean := Is_U and then not MTI.Has_Enum_Rep;
                                       L_Eff  : constant String :=
                                         (if MTI.Has_Enum_Rep
                                          then Emit_Enum_Rep_To_Pos (Ctx, To_String (Low_Reg), To_String (Pir_Ty), MT)
                                          else To_String (Low_Reg));
                                       H_Eff  : constant String :=
                                         (if MTI.Has_Enum_Rep
                                          then Emit_Enum_Rep_To_Pos (Ctx, To_String (High_Reg), To_String (Pir_Ty), MT)
                                          else To_String (High_Reg));
                                       ML_Eff : constant String :=
                                         (if MTI.Has_Enum_Rep
                                          then Emit_Enum_Rep_To_Pos (Ctx, To_String (MLo), To_String (MPir), MT)
                                          else To_String (MLo));
                                       MH_Eff : constant String :=
                                         (if MTI.Has_Enum_Rep
                                          then Emit_Enum_Rep_To_Pos (Ctx, To_String (MHi), To_String (MPir), MT)
                                          else To_String (MHi));
                                       L64    : constant String := Emit_Widen_To_I64 (Ctx, L_Eff, To_String (Pir_Ty), Eff_U);
                                       H64    : constant String := Emit_Widen_To_I64 (Ctx, H_Eff, To_String (Pir_Ty), Eff_U);
                                       ML64   : constant String := Emit_Widen_To_I64 (Ctx, ML_Eff, To_String (MPir), Eff_U);
                                       MH64   : constant String := Emit_Widen_To_I64 (Ctx, MH_Eff, To_String (MPir), Eff_U);
                                       CmpLe  : constant String := (if Eff_U then "cmp_le_u.i64" else "cmp_le_s.i64");
                                       CmpLt  : constant String := (if Eff_U then "cmp_lt_u.i64" else "cmp_lt_s.i64");
                                       CmpGt  : constant String := (if Eff_U then "cmp_gt_u.i64" else "cmp_gt_s.i64");
                                       NonN   : constant String := Pir_Emit.Next_Reg (Ctx.E, "drnn");
                                       BLo    : constant String := Pir_Emit.Next_Reg (Ctx.E, "drlo");
                                       BHi    : constant String := Pir_Emit.Next_Reg (Ctx.E, "drhi");
                                       Bad    : constant String := Pir_Emit.Next_Reg (Ctx.E, "drbd");
                                       Fail   : constant String := Pir_Emit.Next_Reg (Ctx.E, "drfl");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, NonN & " = " & CmpLe & " " & L64 & ", " & H64);
                                       Pir_Emit.Emit_Inst (Ctx.E, BLo & " = " & CmpLt & " " & L64 & ", " & ML64);
                                       Pir_Emit.Emit_Inst (Ctx.E, BHi & " = " & CmpGt & " " & H64 & ", " & MH64);
                                       Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
                                       Pir_Emit.Emit_Inst (Ctx.E, Fail & " = and.i8 " & NonN & ", " & Bad);
                                       Emit_Check_Fail_If (Ctx, Fail, Constraint_Error_Tag (Ctx));
                                    end;
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               return;
            else
               declare
                  MT : constant Node_Id := Resolve_Mark_Type (R.C1);
               begin
                  Emit_Type_Bounds (Ctx, MT, Pir_Ty, Low_Reg, High_Reg);
                  return;
               end;
            end if;
         end if;
      end if;

      -- Fallback: direct subtype mark
      declare
         MT : constant Node_Id := Resolve_Mark_Type (Rng_Node);
      begin
         if Node_Valid (MT) then
            Emit_Type_Bounds (Ctx, MT, Pir_Ty, Low_Reg, High_Reg);
         end if;
      end;
   end Emit_Discrete_Range;

   -- =========================================================================
   -- Duration -> i64 Nanoseconds
   -- =========================================================================

   function Emit_Duration_Ns (Ctx : in out Context; Dur_Expr : Node_Id) return String is
      Dur_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Duration_Decl else Nil_Node_Id);
      V     : constant Expr_Val := Emit_Expr (Ctx, Dur_Expr, Dur_T);
      VTI   : constant Type_Info := Get_Type_Info (Ctx, V.Ada_Type);
   begin
      if VTI.Is_Fixed then
         declare
            Sm : constant IEEE_Float_64 := Get_Fixed_Small_F64 (Ctx, V.Ada_Type);
         begin
            if Sm = 1.0E-9 then
               return Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), False);
            else
               declare
                  I64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), False);
                  F64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "df");
                  Sc  : constant String := Emit_Float_Const (Ctx, Sm * 1.0E9, "f64", "ds");
                  Mul : constant String := Pir_Emit.Next_Reg (Ctx.E, "dm");
                  Res : constant String := Pir_Emit.Next_Reg (Ctx.E, "dns");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, F64 & " = sitofp.f64 " & I64);
                  Pir_Emit.Emit_Inst (Ctx.E, Mul & " = fmul.f64 " & F64 & ", " & Sc);
                  Pir_Emit.Emit_Inst (Ctx.E, Res & " = fptosi.i64 " & Mul);
                  return Res;
               end;
            end if;
         end;
      elsif VTI.Is_Float then
         declare
            F64 : Unbounded_String := V.Reg;
            Sc  : constant String := Emit_Float_Const (Ctx, 1.0E9, "f64", "ns");
            Mul : constant String := Pir_Emit.Next_Reg (Ctx.E, "dm");
            Res : constant String := Pir_Emit.Next_Reg (Ctx.E, "dns");
         begin
            if To_String (V.Pir_Type) = "f32" then
               declare
                  E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fe");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & To_String (V.Reg));
                  F64 := To_Unbounded_String (E64);
               end;
            end if;
            Pir_Emit.Emit_Inst (Ctx.E, Mul & " = fmul.f64 " & To_String (F64) & ", " & Sc);
            Pir_Emit.Emit_Inst (Ctx.E, Res & " = fptosi.i64 " & Mul);
            return Res;
         end;
      else
         declare
            I64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (V.Reg), To_String (V.Pir_Type), VTI.Is_Unsigned);
            Res : constant String := Pir_Emit.Next_Reg (Ctx.E, "dns");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Res & " = mul.i64 " & I64 & ", 1000000000");
            return Res;
         end;
      end if;
   end Emit_Duration_Ns;

   -- =========================================================================
   -- Predefined Operator Code Generation
   -- =========================================================================

   function Resolve_Predefined_Op_Kind (Call_Node : Node_Id) return Asis.Operator_Kinds is
      R     : constant Node_Rec := Get_Node (Call_Node);
      C1    : constant Node_Id := R.C1;
      NArgs : constant Natural := List_Length (R.L1);
      Def   : Node_Id := R.Sem_Def;
      C1_Op : Asis.Operator_Kinds := Not_An_Operator;

      function Normalize_Arity (Op : Asis.Operator_Kinds) return Asis.Operator_Kinds is
      begin
         if NArgs = 1 then
            if Op = A_Plus_Operator then
               return A_Unary_Plus_Operator;
            elsif Op = A_Minus_Operator then
               return A_Unary_Minus_Operator;
            end if;
         elsif NArgs = 2 then
            if Op = A_Unary_Plus_Operator then
               return A_Plus_Operator;
            elsif Op = A_Unary_Minus_Operator then
               return A_Minus_Operator;
            end if;
         end if;
         return Op;
      end Normalize_Arity;
   begin
      if not Node_Valid (C1) or else NArgs not in 1 .. 2 then
         return Not_An_Operator;
      end if;

      declare
         C1R : constant Node_Rec := Get_Node (C1);
      begin
         if C1R.Elem_Kind = An_Expression and then C1R.Expr_Kind = An_Operator_Symbol then
            C1_Op := C1R.Op_Kind;
         elsif C1R.Elem_Kind = An_Expression and then C1R.Expr_Kind = A_Selected_Component
           and then Node_Valid (C1R.C2)
           and then Get_Node (C1R.C2).Elem_Kind = An_Expression
           and then Get_Node (C1R.C2).Expr_Kind = An_Operator_Symbol
         then
            C1_Op := Get_Node (C1R.C2).Op_Kind;
         end if;

         if not Node_Valid (Def) then
            Def := C1R.Sem_Def;
         end if;
         if not Node_Valid (Def) and then C1R.Elem_Kind = An_Expression
           and then C1R.Expr_Kind = A_Selected_Component and then Node_Valid (C1R.C2)
         then
            Def := Get_Node (C1R.C2).Sem_Def;
         end if;
      end;

      if not Node_Valid (Def) then
         if C1_Op /= Not_An_Operator then
            return Normalize_Arity (C1_Op);
         end if;
         return Not_An_Operator;
      end if;

      declare
         Decl : Node_Id := Decl_Of_Def_Name (Def);
      begin
         if not Node_Valid (Decl) then
            Decl := Def;
         end if;

         -- Unwrap generic formal subprogram aliases, renamings, instantiations, and inherited ops
         for Step in 1 .. 16 loop
            exit when not Node_Valid (Decl);
            declare
               DR : constant Node_Rec := Get_Node (Decl);
            begin
               if DR.Is_Implicit_Neq then
                  return Not_An_Operator;
               end if;
               if DR.Elem_Kind = A_Declaration
                 and then DR.Decl_Kind in A_Function_Renaming_Declaration | A_Procedure_Renaming_Declaration
               then
                  if Node_Valid (DR.Sem_Decl) and then DR.Sem_Decl /= Decl then
                     Decl := DR.Sem_Decl;
                  elsif Node_Valid (DR.Sem_Extra) and then DR.Sem_Extra /= Decl then
                     Decl := DR.Sem_Extra;
                  elsif Node_Valid (DR.C2) then
                     declare
                        Ren : constant Node_Id := DR.C2;
                        RR  : constant Node_Rec := Get_Node (Ren);
                     begin
                        if Node_Valid (RR.Sem_Def) then
                           Decl := Decl_Of_Def_Name (RR.Sem_Def);
                        elsif Node_Valid (RR.Sem_Decl) and then RR.Sem_Decl /= Decl then
                           Decl := RR.Sem_Decl;
                        elsif RR.Elem_Kind = An_Expression and then RR.Expr_Kind = A_Selected_Component
                          and then Node_Valid (RR.C2)
                        then
                           if Node_Valid (Get_Node (RR.C2).Sem_Def) then
                              Decl := Decl_Of_Def_Name (Get_Node (RR.C2).Sem_Def);
                           elsif Node_Valid (Get_Node (RR.C2).Sem_Decl) then
                              Decl := Get_Node (RR.C2).Sem_Decl;
                           else
                              exit;
                           end if;
                        else
                           exit;
                        end if;
                     end;
                  else
                     exit;
                  end if;
               elsif DR.Elem_Kind = A_Declaration
                 and then DR.Decl_Kind in A_Function_Instantiation | A_Procedure_Instantiation
                 and then Node_Valid (DR.Sem_Decl) and then DR.Sem_Decl /= Decl
               then
                  Decl := DR.Sem_Decl;
               elsif DR.Is_Part_Of_Inherited and then not DR.Is_Abstract
                 and then Node_Valid (DR.Sem_Extra) and then DR.Sem_Extra /= Decl
               then
                  Decl := DR.Sem_Extra;
               else
                  exit;
               end if;
            end;
         end loop;

         if not Node_Valid (Decl) then
            return Not_An_Operator;
         end if;

         declare
            DR : constant Node_Rec := Get_Node (Decl);
         begin
            if DR.Is_Implicit_Neq then
               return Not_An_Operator;
            end if;
            if not (DR.Is_Predefined
                    or else DR.Decl_Origin = An_Implicit_Predefined_Declaration
                    or else DR.Is_Part_Of_Implicit)
            then
               return Not_An_Operator;
            end if;

            declare
               DN : constant Node_Id := First_Def_Name (Decl);
            begin
               if Node_Valid (DN)
                 and then Get_Node (DN).Def_Name_Kind = A_Defining_Operator_Symbol
                 and then Get_Node (DN).Op_Kind /= Not_An_Operator
               then
                  return Normalize_Arity (Get_Node (DN).Op_Kind);
               elsif DR.Op_Kind /= Not_An_Operator then
                  return Normalize_Arity (DR.Op_Kind);
               elsif C1_Op /= Not_An_Operator then
                  return Normalize_Arity (C1_Op);
               end if;
            end;
         end;
      end;

      return Not_An_Operator;
   end Resolve_Predefined_Op_Kind;

   function Is_Predefined_Op_Call (Call_Node : Node_Id) return Boolean is
   begin
      return Resolve_Predefined_Op_Kind (Call_Node) /= Not_An_Operator;
   end Is_Predefined_Op_Call;

   function Emit_Checked_Signed_Arith
     (Ctx    : in out Context;
      Op     : String;
      Pir_Ty : String;
      L, R   : String) return String
   is
      Res : constant String := Pir_Emit.Next_Reg (Ctx.E, "ar");
   begin
      if Ctx.Enable_Checks then
         declare
            Ovf : constant String := Pir_Emit.Next_Reg (Ctx.E, "ovf");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Res & ", " & Ovf & " = " & Op & "_ovf_s." & Pir_Ty & " " & L & ", " & R);
            Emit_Check_Fail_If (Ctx, Ovf, Constraint_Error_Tag (Ctx));
         end;
      else
         Pir_Emit.Emit_Inst (Ctx.E, Res & " = " & Op & "." & Pir_Ty & " " & L & ", " & R);
      end if;
      return Res;
   end Emit_Checked_Signed_Arith;

   function Emit_Div_By_Zero_Guard
     (Ctx       : in out Context;
      Pir_Ty    : String;
      L, R      : String;
      Is_Signed : Boolean;
      Trap_Min  : Boolean) return String
   is
      -- Returns a safe divisor/flag; raises Constraint_Error on div by 0 (and INT_MIN / -1 when Trap_Min)
      Zero : constant String := Emit_Int_Const (Ctx, 0, Pir_Ty, "z");
      Is_Z : constant String := Pir_Emit.Next_Reg (Ctx.E, "dz");
   begin
      Pir_Emit.Emit_Inst (Ctx.E, Is_Z & " = cmp_eq." & Pir_Ty & " " & R & ", " & Zero);
      Emit_Check_Fail_If (Ctx, Is_Z, Constraint_Error_Tag (Ctx));

      if Is_Signed and then Trap_Min then
         declare
            Bits   : constant Natural := Int_Bits_Of_Pir (Pir_Ty);
            Min_C  : constant String := Emit_Int_Const (Ctx, Signed_Min_For_Bits (Bits), Pir_Ty, "imin");
            Neg1   : constant String := Emit_Int_Const (Ctx, -1, Pir_Ty, "m1");
            Is_Min : constant String := Pir_Emit.Next_Reg (Ctx.E, "im");
            Is_M1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "m1c");
            Both   : constant String := Pir_Emit.Next_Reg (Ctx.E, "dovf");
         begin
            Pir_Emit.Emit_Inst (Ctx.E, Is_Min & " = cmp_eq." & Pir_Ty & " " & L & ", " & Min_C);
            Pir_Emit.Emit_Inst (Ctx.E, Is_M1  & " = cmp_eq." & Pir_Ty & " " & R & ", " & Neg1);
            Pir_Emit.Emit_Inst (Ctx.E, Both   & " = and.i8 " & Is_Min & ", " & Is_M1);
            Emit_Check_Fail_If (Ctx, Both, Constraint_Error_Tag (Ctx));
         end;
      end if;
      return R;
   end Emit_Div_By_Zero_Guard;

   function Emit_Modular_Arith
     (Ctx      : in out Context;
      Op       : Asis.Operator_Kinds;
      Pir_Ty   : String;
      Mod_Type : Node_Id;
      L, R     : String) return String
   is
      MTI    : constant Type_Info := Get_Type_Info (Ctx, Mod_Type);
      M      : constant Unsigned_64 := MTI.Modulus_U64;
      Bits   : constant Natural := Int_Bits_Of_Pir (Pir_Ty);
      Is_Pow2 : constant Boolean := (M = 0) or else ((M and (M - 1)) = 0);
      Res    : constant String := Pir_Emit.Next_Reg (Ctx.E, "mar");
   begin
      if Is_Pow2 then
         case Op is
            when A_Plus_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = add." & Pir_Ty & " " & L & ", " & R);
            when A_Minus_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = sub." & Pir_Ty & " " & L & ", " & R);
            when A_Multiply_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = mul." & Pir_Ty & " " & L & ", " & R);
            when An_And_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = and." & Pir_Ty & " " & L & ", " & R);
            when An_Or_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = or." & Pir_Ty & " " & L & ", " & R);
            when An_Xor_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = xor." & Pir_Ty & " " & L & ", " & R);
            when others =>
               return L;
         end case;
         return Emit_Mod_Mask (Ctx, Res, Pir_Ty, Mod_Type);
      end if;

      -- Non-power-of-two modulus M (exact arithmetic in wider unsigned integer!)
      declare
         WTy : constant String := (if Bits < 64 then "i64" else "i128");
         LW  : constant String := Emit_Int_Convert (Ctx, L, Pir_Ty, WTy, True);
         RW  : constant String := Emit_Int_Convert (Ctx, R, Pir_Ty, WTy, True);
         MC  : constant String := Emit_U64_Const (Ctx, M, WTy, "mc");
      begin
         case Op is
            when A_Plus_Operator =>
               declare
                  Sum : constant String := Pir_Emit.Next_Reg (Ctx.E, "msum");
                  Rem_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrem");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Sum & " = add." & WTy & " " & LW & ", " & RW);
                  Pir_Emit.Emit_Inst (Ctx.E, Rem_R & " = rem_u." & WTy & " " & Sum & ", " & MC);
                  return Emit_Int_Convert (Ctx, Rem_R, WTy, Pir_Ty, True);
               end;

            when A_Minus_Operator =>
               -- (L - R) mod M = (L + M - R) mod M (never underflows!)
               declare
                  LM  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mlm");
                  Dif : constant String := Pir_Emit.Next_Reg (Ctx.E, "mdif");
                  Rem_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrem");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, LM  & " = add." & WTy & " " & LW & ", " & MC);
                  Pir_Emit.Emit_Inst (Ctx.E, Dif & " = sub." & WTy & " " & LM & ", " & RW);
                  Pir_Emit.Emit_Inst (Ctx.E, Rem_R & " = rem_u." & WTy & " " & Dif & ", " & MC);
                  return Emit_Int_Convert (Ctx, Rem_R, WTy, Pir_Ty, True);
               end;

            when A_Multiply_Operator =>
               declare
                  Prod  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mpr");
                  Rem_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "mrem");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Prod  & " = mul." & WTy & " " & LW & ", " & RW);
                  Pir_Emit.Emit_Inst (Ctx.E, Rem_R & " = rem_u." & WTy & " " & Prod & ", " & MC);
                  return Emit_Int_Convert (Ctx, Rem_R, WTy, Pir_Ty, True);
               end;

            when An_And_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = and." & Pir_Ty & " " & L & ", " & R);
               return Emit_Mod_Mask (Ctx, Res, Pir_Ty, Mod_Type);

            when An_Or_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = or." & Pir_Ty & " " & L & ", " & R);
               return Emit_Mod_Mask (Ctx, Res, Pir_Ty, Mod_Type);

            when An_Xor_Operator =>
               Pir_Emit.Emit_Inst (Ctx.E, Res & " = xor." & Pir_Ty & " " & L & ", " & R);
               return Emit_Mod_Mask (Ctx, Res, Pir_Ty, Mod_Type);

            when others =>
               return L;
         end case;
      end;
   end Emit_Modular_Arith;

   function Emit_Predefined_Op
     (Ctx         : in out Context;
      Call_Node   : Node_Id;
      Target_Type : Node_Id) return Expr_Val
   is
      R     : constant Node_Rec := Get_Node (Call_Node);
      Op    : constant Asis.Operator_Kinds := Resolve_Predefined_Op_Kind (Call_Node);
      NArgs : constant Natural := List_Length (R.L1);
      Res_T : constant Node_Id := Pick_Type (Ctx, R.Sem_Type, Target_Type);
      Bool_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
      Res   : Expr_Val;

      function Arg_Expr (Idx : Positive) return Node_Id is
         A : constant Node_Id := List_Item (R.L1, Idx);
      begin
         if NArgs = 2 then
            declare
               A1 : constant Node_Id := List_Item (R.L1, 1);
               A2 : constant Node_Id := List_Item (R.L1, 2);
            begin
               if Get_Node (A1).Elem_Kind = An_Association and then Node_Valid (Get_Node (A1).C1) then
                  declare
                     Def    : Node_Id := R.Sem_Def;
                     Decl   : Node_Id := Nil_Node_Id;
                     FName1 : Unbounded_String;
                     FName2 : Unbounded_String;
                     Pos_K  : Natural := 0;
                  begin
                     if not Node_Valid (Def) and then Node_Valid (R.C1) then
                        Def := Get_Node (R.C1).Sem_Def;
                     end if;
                     if Node_Valid (Def) then
                        Decl := Decl_Of_Def_Name (Def);
                     end if;
                     if Node_Valid (Decl) then
                        for PI in 1 .. List_Length (Get_Node (Decl).L2) loop
                           declare
                              PS : constant Node_Id := List_Item (Get_Node (Decl).L2, PI);
                           begin
                              for NI in 1 .. List_Length (Get_Node (PS).L1) loop
                                 Pos_K := Pos_K + 1;
                                 declare
                                    Nm : constant String := To_Lower (Name_Text (Get_Node (List_Item (Get_Node (PS).L1, NI)).Name));
                                 begin
                                    if Pos_K = 1 then
                                       FName1 := To_Unbounded_String (Nm);
                                    elsif Pos_K = 2 then
                                       FName2 := To_Unbounded_String (Nm);
                                    end if;
                                 end;
                              end loop;
                           end;
                        end loop;
                     end if;
                     declare
                        Want : constant String :=
                          (if Idx = 1 then (if Length (FName1) > 0 then To_String (FName1) else "left")
                           else (if Length (FName2) > 0 then To_String (FName2) else "right"));
                     begin
                        for AI in 1 .. 2 loop
                           declare
                              Item : constant Node_Id := (if AI = 1 then A1 else A2);
                              IR   : constant Node_Rec := Get_Node (Item);
                           begin
                              if IR.Elem_Kind = An_Association and then Node_Valid (IR.C1)
                                and then To_Lower (Name_Text (Get_Node (IR.C1).Name)) = Want
                              then
                                 return IR.C2;
                              end if;
                           end;
                        end loop;
                     end;
                  end;
               end if;
            end;
         end if;
         if Get_Node (A).Elem_Kind = An_Association then
            return Get_Node (A).C2;
         end if;
         return A;
      end Arg_Expr;
   begin
      -- Unary Operators
      if NArgs = 1 then
         declare
            A1  : constant Node_Id := Arg_Expr (1);
            V   : constant Expr_Val := Emit_Expr (Ctx, A1, Res_T);
            VT  : constant Node_Id := Pick_Type (Ctx, V.Ada_Type, Res_T);
            VTI : constant Type_Info := Get_Type_Info (Ctx, VT);
            PT  : constant String := To_String (V.Pir_Type);
         begin
            -- Boolean array unary "not"
            if Op = A_Not_Operator and then VTI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
               return A95_CG_Expr.Arrays.Emit_Array_Logical (Ctx, "not", A1, Nil_Node_Id, Res_T);
            end if;

            case Op is
               when A_Unary_Plus_Operator =>
                  return V;

               when A_Unary_Minus_Operator =>
                  Res := V;
                  if VTI.Is_Float then
                     declare
                        NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "fneg");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, NR & " = fneg." & PT & " " & To_String (V.Reg));
                        Res.Reg := To_Unbounded_String (NR);
                     end;
                  elsif VTI.Is_Modular then
                     -- Modular unary negation: (M - x) mod M (0 if x = 0)
                     declare
                        M : constant Unsigned_64 := VTI.Modulus_U64;
                     begin
                        if M = 0 or else (M and (M - 1)) = 0 then
                           declare
                              NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "mneg");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, NR & " = neg." & PT & " " & To_String (V.Reg));
                              Res.Reg := To_Unbounded_String (Emit_Mod_Mask (Ctx, NR, PT, VT));
                           end;
                        else
                           declare
                              Z   : constant String := Emit_U64_Const (Ctx, 0, PT, "z");
                              MC  : constant String := Emit_U64_Const (Ctx, M, PT, "mc");
                              IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "iz");
                              Dif : constant String := Pir_Emit.Next_Reg (Ctx.E, "md");
                              Sel : constant String := Pir_Emit.Next_Reg (Ctx.E, "mn");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq." & PT & " " & To_String (V.Reg) & ", " & Z);
                              Pir_Emit.Emit_Inst (Ctx.E, Dif & " = sub." & PT & " " & MC & ", " & To_String (V.Reg));
                              Pir_Emit.Emit_Inst (Ctx.E, Sel & " = select." & PT & " " & IsZ & ", " & Z & ", " & Dif);
                              Res.Reg := To_Unbounded_String (Sel);
                           end;
                        end if;
                     end;
                  elsif VTI.Is_Unsigned then
                     -- 'Size-packed non-negative signed integer: widen to signed base type before negating
                     declare
                        V_Is_Uns : constant Boolean := To_String (V.Pir_Type) = To_String (VTI.Pir_Type);
                        Arith_PT : constant String := (if Int_Bits_Of_Pir (PT) < 32 then "i32" else "i64");
                        Wide_V   : constant String := Emit_Int_Convert (Ctx, To_String (V.Reg), PT, Arith_PT, V_Is_Uns);
                        Zero     : constant String := Emit_Int_Const (Ctx, 0, Arith_PT, "z");
                     begin
                        Res.Pir_Type := To_Unbounded_String (Arith_PT);
                        Res.Align    := Int_Bits_Of_Pir (Arith_PT) / 8;
                        Res.Reg      := To_Unbounded_String (Emit_Checked_Signed_Arith (Ctx, "sub", Arith_PT, Zero, Wide_V));
                     end;
                  else
                     declare
                        Zero : constant String := Emit_Int_Const (Ctx, 0, PT, "z");
                     begin
                        Res.Reg := To_Unbounded_String (Emit_Checked_Signed_Arith (Ctx, "sub", PT, Zero, To_String (V.Reg)));
                     end;
                  end if;
                  return Res;

               when An_Abs_Operator =>
                  Res := V;
                  if VTI.Is_Float then
                     declare
                        AR : constant String := Pir_Emit.Next_Reg (Ctx.E, "fabs");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, AR & " = fabs." & PT & " " & To_String (V.Reg));
                        Res.Reg := To_Unbounded_String (AR);
                     end;
                  elsif VTI.Is_Unsigned and then To_String (V.Pir_Type) = To_String (VTI.Pir_Type) then
                     return V;
                  else
                     if Ctx.Enable_Checks then
                        declare
                           Bits   : constant Natural := Int_Bits_Of_Pir (PT);
                           Min_C  : constant String := Emit_Int_Const (Ctx, Signed_Min_For_Bits (Bits), PT, "imin");
                           Is_Min : constant String := Pir_Emit.Next_Reg (Ctx.E, "am");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Is_Min & " = cmp_eq." & PT & " " & To_String (V.Reg) & ", " & Min_C);
                           Emit_Check_Fail_If (Ctx, Is_Min, Constraint_Error_Tag (Ctx));
                        end;
                     end if;
                     declare
                        AR : constant String := Pir_Emit.Next_Reg (Ctx.E, "abs");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, AR & " = abs." & PT & " " & To_String (V.Reg));
                        Res.Reg := To_Unbounded_String (AR);
                     end;
                  end if;
                  return Res;

               when A_Not_Operator =>
                  Res := V;
                  if VTI.Is_Modular then
                     -- RM 4.5.6(4): not X = (Modulus - 1) - X
                     declare
                        M   : constant Unsigned_64 := VTI.Modulus_U64;
                        Max : constant Unsigned_64 := (if M = 0 then Unsigned_64'Last else M - 1);
                        MC  : constant String := Emit_U64_Const (Ctx, Max, PT, "mmax");
                        NR  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mnot");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, NR & " = sub." & PT & " " & MC & ", " & To_String (V.Reg));
                        Res.Reg := To_Unbounded_String (NR);
                     end;
                  else
                     declare
                        NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "bnot");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & To_String (V.Reg) & ", 1");
                        Res.Reg := To_Unbounded_String (NR);
                     end;
                  end if;
                  return Res;

               when others =>
                  return V;
            end case;
         end;
      end if;

      -- Binary Operators
      if NArgs = 2 then
         declare
            E1  : constant Node_Id := Arg_Expr (1);
            E2  : constant Node_Id := Arg_Expr (2);
         begin
            -- Concatenation "&"
            if Op = A_Concatenate_Operator then
               return A95_CG_Expr.Arrays.Emit_Array_Concat (Ctx, E1, E2, Res_T);
            end if;

            -- Check for array logical or array comparison before evaluating scalars
            declare
               T1 : constant Node_Id := Get_Node (E1).Sem_Type;
               T2 : constant Node_Id := Get_Node (E2).Sem_Type;
               Op_T_Hint : constant Node_Id :=
                 (if Op in An_Equal_Operator | A_Not_Equal_Operator
                         | A_Less_Than_Operator | A_Less_Than_Or_Equal_Operator
                         | A_Greater_Than_Operator | A_Greater_Than_Or_Equal_Operator
                  then Pick_Type (Ctx, T1, T2)
                  elsif Op = An_Exponentiate_Operator
                  then Res_T
                  else Pick_Type (Ctx, Res_T, Pick_Type (Ctx, T1, T2)));
               HTI : constant Type_Info := Get_Type_Info (Ctx, Op_T_Hint);
            begin
               if HTI.Kind in TK_Constrained_Array | TK_Unconstrained_Array then
                  case Op is
                     when An_Equal_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Compare (Ctx, "=", E1, E2);
                     when A_Not_Equal_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Compare (Ctx, "/=", E1, E2);
                     when A_Less_Than_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Compare (Ctx, "<", E1, E2);
                     when A_Less_Than_Or_Equal_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Compare (Ctx, "<=", E1, E2);
                     when A_Greater_Than_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Compare (Ctx, ">", E1, E2);
                     when A_Greater_Than_Or_Equal_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Compare (Ctx, ">=", E1, E2);
                     when An_And_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Logical (Ctx, "and", E1, E2, Res_T);
                     when An_Or_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Logical (Ctx, "or", E1, E2, Res_T);
                     when An_Xor_Operator =>
                        return A95_CG_Expr.Arrays.Emit_Array_Logical (Ctx, "xor", E1, E2, Res_T);
                     when others =>
                        null;
                  end case;
               end if;

               -- Exponentiation "**" (RHS is always Integer!)
               if Op = An_Exponentiate_Operator then
                  declare
                     LV   : constant Expr_Val := Emit_Expr (Ctx, E1, Res_T);
                     RV   : constant Expr_Val := Emit_Expr (Ctx, E2, (if Ctx.Sem /= null then Ctx.Sem.Std.Integer_Decl else Nil_Node_Id));
                     LT   : constant Node_Id := Pick_Type (Ctx, LV.Ada_Type, Res_T);
                     LTI  : constant Type_Info := Get_Type_Info (Ctx, LT);
                     Exp32 : constant String := Emit_Int_Convert (Ctx, To_String (RV.Reg), To_String (RV.Pir_Type), "i32", False);
                     Call_R : Unbounded_String;
                  begin
                     if LTI.Is_Float then
                        declare
                           B64 : Unbounded_String := LV.Reg;
                        begin
                           if To_String (LV.Pir_Type) = "f32" then
                              declare
                                 E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fe");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & To_String (LV.Reg));
                                 B64 := To_Unbounded_String (E64);
                              end;
                           end if;
                           Emit_Call_Or_Invoke (Ctx, "@__ada_fpow_f64", To_String (B64) & ", " & Exp32, "f64", Call_R);
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := LT;
                           Res.Pir_Type := LTI.Pir_Type;
                           Res.Align    := LTI.Align;
                           if To_String (LTI.Pir_Type) = "f32" then
                              declare
                                 F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ft");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (Call_R));
                                 Res.Reg := To_Unbounded_String (F32);
                              end;
                           else
                              Res.Reg := Call_R;
                           end if;
                           return Res;
                        end;
                     elsif LTI.Is_Modular then
                        declare
                           B64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), True);
                           Mod_C : constant String := Emit_U64_Const (Ctx, LTI.Modulus_U64, "i64", "mmod");
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_mpow_u64", B64 & ", " & Exp32 & ", " & Mod_C, "i64", Call_R);
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := LT;
                           Res.Pir_Type := LTI.Pir_Type;
                           Res.Align    := LTI.Align;
                           Res.Reg      := To_Unbounded_String
                             (Emit_Int_Convert (Ctx, To_String (Call_R), "i64", To_String (LTI.Pir_Type), True));
                           return Res;
                        end;
                     else
                        declare
                           L_Is_Uns : constant Boolean :=
                             LTI.Is_Unsigned and then To_String (LV.Pir_Type) = To_String (LTI.Pir_Type);
                           B64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), L_Is_Uns);
                           Chk : constant String := Emit_Int_Const (Ctx, (if Ctx.Enable_Checks then 1 else 0), "i32", "ck");
                        begin
                           Emit_Call_Or_Invoke (Ctx, "@__ada_ipow_i64", B64 & ", " & Exp32 & ", " & Chk, "i64", Call_R);
                           if Ctx.Enable_Checks then
                              -- RM 4.5.6(11): Integer "**" checks overflow against LT'Base
                              -- (the unconstrained hardware base range), NOT the constrained first subtype!
                              declare
                                 Bits : constant Natural := Int_Bits_Of_Pir (To_String (LTI.Pir_Type));
                              begin
                                 if Bits < 64 then
                                    declare
                                       Lo_V : constant Integer_64 :=
                                         (if LTI.Is_Unsigned then 0 else Signed_Min_For_Bits (Bits));
                                       Hi_V : constant Integer_64 :=
                                         (if LTI.Is_Unsigned
                                          then Integer_64 (Unsigned_Max_For_Bits (Bits))
                                          else Signed_Max_For_Bits (Bits));
                                       LoC  : constant String := Emit_Int_Const (Ctx, Lo_V, "i64", "plo");
                                       HiC  : constant String := Emit_Int_Const (Ctx, Hi_V, "i64", "phi");
                                       BLo  : constant String := Pir_Emit.Next_Reg (Ctx.E, "pbl");
                                       BHi  : constant String := Pir_Emit.Next_Reg (Ctx.E, "pbh");
                                       Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "pbd");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, BLo & " = cmp_lt_s.i64 " & To_String (Call_R) & ", " & LoC);
                                       Pir_Emit.Emit_Inst (Ctx.E, BHi & " = cmp_gt_s.i64 " & To_String (Call_R) & ", " & HiC);
                                       Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & BLo & ", " & BHi);
                                       Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                                    end;
                                 end if;
                              end;
                           end if;
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := LT;
                           Res.Pir_Type := LTI.Pir_Type;
                           Res.Align    := LTI.Align;
                           Res.Reg      := To_Unbounded_String
                             (Emit_Int_Convert (Ctx, To_String (Call_R), "i64", To_String (LTI.Pir_Type), LTI.Is_Unsigned));
                           return Res;
                        end;
                     end if;
                  end;
               end if;

               -- Evaluate both operands
               declare
                  Is_Fix_MulDiv : constant Boolean :=
                    Op in A_Multiply_Operator | A_Divide_Operator and then HTI.Is_Fixed;
                  T1_Int : constant Boolean :=
                    Node_Valid (T1) and then (Is_Integer (T1) or else Is_Universal_Int (Ctx.Sem.all, T1));
                  T2_Int : constant Boolean :=
                    Node_Valid (T2) and then (Is_Integer (T2) or else Is_Universal_Int (Ctx.Sem.all, T2));
                  Both_UR : constant Boolean :=
                    Is_Fix_MulDiv
                    and then Node_Valid (T1) and then Is_Universal_Real (Ctx.Sem.all, T1)
                    and then Node_Valid (T2) and then Is_Universal_Real (Ctx.Sem.all, T2);
                  LV  : constant Expr_Val :=
                    Emit_Expr (Ctx, E1, (if (Is_Fix_MulDiv and then T1_Int) or else Both_UR then Nil_Node_Id else Op_T_Hint));
                  RV  : constant Expr_Val :=
                    Emit_Expr (Ctx, E2, (if (Is_Fix_MulDiv and then T2_Int) or else Both_UR then Nil_Node_Id else Op_T_Hint));
                  LTI : constant Type_Info := Get_Type_Info (Ctx, LV.Ada_Type);
                  RTI : constant Type_Info := Get_Type_Info (Ctx, RV.Ada_Type);
               begin
                  -- Composite Record Equality (= and /=)
                  if Op in An_Equal_Operator | A_Not_Equal_Operator and then LTI.Kind = TK_Record then
                     declare
                        Eq_R : constant String :=
                          A95_CG_Expr.Composite.Emit_Record_Equal (Ctx, To_String (LV.Reg), To_String (RV.Reg), LV.Ada_Type);
                     begin
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := Bool_T;
                        Res.Pir_Type := To_Unbounded_String ("i8");
                        Res.Align    := 1;
                        if Op = A_Not_Equal_Operator then
                           declare
                              NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "rne");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & Eq_R & ", 1");
                              Res.Reg := To_Unbounded_String (NR);
                           end;
                        else
                           Res.Reg := To_Unbounded_String (Eq_R);
                        end if;
                        return Res;
                     end;
                  end if;

                  -- Class-Wide Equality (= and /=, RM 4.5.2(23)): tags must match, then dispatch
                  -- component-wise equality for the matching concrete tagged descendant (so array
                  -- descriptors, strings, floats, and padding bytes are compared accurately!).
                  if Op in An_Equal_Operator | A_Not_Equal_Operator
                    and then (LTI.Kind = TK_Class_Wide or else RTI.Kind = TK_Class_Wide)
                  then
                     declare
                        CW_Root  : constant Node_Id :=
                          Specific_Type_Of
                            (if LTI.Kind = TK_Class_Wide then LV.Ada_Type else RV.Ada_Type);
                        L_Tag    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwlt");
                        R_Tag    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrt");
                        Tag_Eq   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwte");
                        Res_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwer");
                        IV_Slot  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwei");
                        Same_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_s");
                        Hdr_L    : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_h");
                        Bdy_L    : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_b");
                        Nxt_L    : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_n");
                        Ok_L     : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_o");
                        Done_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_d");
                        Dyn_Sz   : Unbounded_String;
                        Cur_I    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwi");
                        Cond     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwc");
                        LP       : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwlp");
                        RP       : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrp");
                        LB       : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwlb");
                        RB       : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwrb");
                        BEq      : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwbe");
                        Nxt_I    : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwni");
                        Eq_R     : constant String := Pir_Emit.Next_Reg (Ctx.E, "cweq");
                        Cands    : Node_Vecs.Vector;
                        Seen     : A95_CG_State.Node_Sets.Set;

                        procedure Maybe_Add_Cand (T : Node_Id) is
                           FT : Node_Id;
                        begin
                           if not Node_Valid (T) then
                              return;
                           end if;
                           FT := Full_Type_Decl (Base_Type_Decl (T));
                           if not Node_Valid (FT) or else Seen.Contains (FT) then
                              return;
                           end if;
                           if Is_Class_Wide (FT) or else not Is_Tagged (FT) or else Is_Abstract_Type (FT) then
                              return;
                           end if;
                           if Node_Valid (CW_Root) and then not Is_Ancestor_Of (CW_Root, FT) then
                              return;
                           end if;
                           Seen.Include (FT);
                           Cands.Append (FT);
                        end Maybe_Add_Cand;

                        procedure Add_Operand_Specific (N : Node_Id) is
                           Cur : Node_Id := N;
                        begin
                           for Step in 1 .. 8 loop
                              exit when not Node_Valid (Cur) or else Get_Node (Cur).Elem_Kind /= An_Expression;
                              declare
                                 CR : constant Node_Rec := Get_Node (Cur);
                              begin
                                 if Node_Valid (CR.Sem_Type) and then not Is_Class_Wide (CR.Sem_Type) then
                                    Maybe_Add_Cand (CR.Sem_Type);
                                 end if;
                                 if CR.Expr_Kind = A_Parenthesized_Expression then
                                    Cur := CR.C1;
                                 elsif CR.Expr_Kind in A_Type_Conversion | A_Qualified_Expression then
                                    Cur := CR.C2;
                                 else
                                    exit;
                                 end if;
                              end;
                           end loop;
                        end Add_Operand_Specific;
                     begin
                        Maybe_Add_Cand (CW_Root);
                        Add_Operand_Specific (E1);
                        Add_Operand_Specific (E2);
                        for Cur in Ctx.Tag_Syms.Iterate loop
                           Maybe_Add_Cand (Node_Str_Maps.Key (Cur));
                        end loop;
                        for Cur in Ctx.Types.Iterate loop
                           Maybe_Add_Cand (Type_Maps.Key (Cur));
                        end loop;

                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, Res_Slot & " = alloca i8, align 1");
                        Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca i64, align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i8 0, " & Res_Slot & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, L_Tag & " = load.ptr " & To_String (LV.Reg) & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, R_Tag & " = load.ptr " & To_String (RV.Reg) & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, Tag_Eq & " = cmp_eq.ptr " & L_Tag & ", " & R_Tag);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Tag_Eq & ", " & Same_L & ", " & Done_L);

                        Pir_Emit.Emit_Label (Ctx.E, Same_L);
                        for CI in 1 .. Natural (Cands.Length) loop
                           declare
                              CT    : constant Node_Id := Cands.Element (CI);
                              CTI   : constant Type_Info := Get_Type_Info (Ctx, CT);
                           begin
                              if CTI.Kind = TK_Record then
                                 declare
                                    TSym  : constant String := Ensure_Tag_Descriptor (Ctx, CT);
                                    CTag  : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwct");
                                    Is_CT : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwcm");
                                    Hit_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_m");
                                    Mis_L : constant String := Pir_Emit.Next_Label (Ctx.E, "cweq_x");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, CTag & " = addr " & TSym);
                                    Pir_Emit.Emit_Inst (Ctx.E, Is_CT & " = cmp_eq.ptr " & L_Tag & ", " & CTag);
                                    Pir_Emit.Emit_Term (Ctx.E, "br " & Is_CT & ", " & Hit_L & ", " & Mis_L);
                                    Pir_Emit.Emit_Label (Ctx.E, Hit_L);
                                    declare
                                       CEq : constant String :=
                                         A95_CG_Expr.Composite.Emit_Record_Equal
                                           (Ctx, To_String (LV.Reg), To_String (RV.Reg), CT);
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & CEq & ", " & Res_Slot & ", align 1");
                                    end;
                                    if not Pir_Emit.Is_Terminated (Ctx.E) then
                                       Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
                                    end if;
                                    Pir_Emit.Emit_Label (Ctx.E, Mis_L);
                                 end;
                              end if;
                           end;
                        end loop;

                        Emit_Call_Or_Invoke (Ctx, "@__ada_tag_size", L_Tag, "i64", Dyn_Sz, Nounwind => True);
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);

                        Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                        Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Dyn_Sz));
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & Ok_L);

                        Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                        Pir_Emit.Emit_Inst (Ctx.E, LP & " = ptr_add.i64 " & To_String (LV.Reg) & ", " & Cur_I);
                        Pir_Emit.Emit_Inst (Ctx.E, RP & " = ptr_add.i64 " & To_String (RV.Reg) & ", " & Cur_I);
                        Pir_Emit.Emit_Inst (Ctx.E, LB & " = load.i8 " & LP & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, RB & " = load.i8 " & RP & ", align 1");
                        Pir_Emit.Emit_Inst (Ctx.E, BEq & " = cmp_eq.i8 " & LB & ", " & RB);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & BEq & ", " & Nxt_L & ", " & Done_L);

                        Pir_Emit.Emit_Label (Ctx.E, Nxt_L);
                        Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);

                        Pir_Emit.Emit_Label (Ctx.E, Ok_L);
                        Pir_Emit.Emit_Inst (Ctx.E, "store.i8 1, " & Res_Slot & ", align 1");
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);

                        Pir_Emit.Emit_Label (Ctx.E, Done_L);
                        Pir_Emit.Emit_Inst (Ctx.E, Eq_R & " = load.i8 " & Res_Slot & ", align 1");
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := Bool_T;
                        Res.Pir_Type := To_Unbounded_String ("i8");
                        Res.Align    := 1;
                        if Op = A_Not_Equal_Operator then
                           declare
                              NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "cwne");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & Eq_R & ", 1");
                              Res.Reg := To_Unbounded_String (NR);
                           end;
                        else
                           Res.Reg := To_Unbounded_String (Eq_R);
                        end if;
                        return Res;
                     end;
                  end if;

                  -- Fat Subprogram Pointer Equality (= and /=)
                  if Op in An_Equal_Operator | A_Not_Equal_Operator and then LTI.Kind = TK_Fat_Subp then
                     declare
                        P1F : constant String := Pir_Emit.Next_Reg (Ctx.E, "f1p");
                        P1S : constant String := Pir_Emit.Next_Reg (Ctx.E, "s1p");
                        P2F : constant String := Pir_Emit.Next_Reg (Ctx.E, "f2p");
                        P2S : constant String := Pir_Emit.Next_Reg (Ctx.E, "s2p");
                        F1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "f1");
                        S1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "s1");
                        F2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "f2");
                        S2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "s2");
                        EF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ef");
                        ES  : constant String := Pir_Emit.Next_Reg (Ctx.E, "es");
                        Eq  : constant String := Pir_Emit.Next_Reg (Ctx.E, "feq");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, P1F & " = field_ptr @AdaFatSubp, " & To_String (LV.Reg) & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, P1S & " = field_ptr @AdaFatSubp, " & To_String (LV.Reg) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, P2F & " = field_ptr @AdaFatSubp, " & To_String (RV.Reg) & ", 0");
                        Pir_Emit.Emit_Inst (Ctx.E, P2S & " = field_ptr @AdaFatSubp, " & To_String (RV.Reg) & ", 1");
                        Pir_Emit.Emit_Inst (Ctx.E, F1  & " = load.ptr " & P1F & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, S1  & " = load.ptr " & P1S & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, F2  & " = load.ptr " & P2F & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, S2  & " = load.ptr " & P2S & ", align 8");
                        Pir_Emit.Emit_Inst (Ctx.E, EF  & " = cmp_eq.ptr " & F1 & ", " & F2);
                        Pir_Emit.Emit_Inst (Ctx.E, ES  & " = cmp_eq.ptr " & S1 & ", " & S2);
                        Pir_Emit.Emit_Inst (Ctx.E, Eq  & " = and.i8 " & EF & ", " & ES);
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := Bool_T;
                        Res.Pir_Type := To_Unbounded_String ("i8");
                        Res.Align    := 1;
                        if Op = A_Not_Equal_Operator then
                           declare
                              NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "fne");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & Eq & ", 1");
                              Res.Reg := To_Unbounded_String (NR);
                           end;
                        else
                           Res.Reg := To_Unbounded_String (Eq);
                        end if;
                        return Res;
                     end;
                  end if;

                  -- Fixed-Point * / with Integer, Fixed-Point, or Universal_Real (f64)
                  if Op in A_Multiply_Operator | A_Divide_Operator
                    and then (LTI.Is_Fixed or else RTI.Is_Fixed or else HTI.Is_Fixed)
                  then
                     declare
                        Out_T   : constant Node_Id :=
                          Pick_Type (Ctx, Res_T,
                            (if HTI.Is_Fixed then Op_T_Hint
                             elsif LTI.Is_Fixed then LV.Ada_Type
                             else RV.Ada_Type));
                        OTI     : constant Type_Info := Get_Type_Info (Ctx, Out_T);
                        OT_Pir  : constant String := To_String (OTI.Pir_Type);
                        L_Pir   : constant String := To_String (LV.Pir_Type);
                        R_Pir   : constant String := To_String (RV.Pir_Type);
                        L_Is_Fl : constant Boolean := LTI.Is_Float or else L_Pir = "f64" or else L_Pir = "f32";
                        R_Is_Fl : constant Boolean := RTI.Is_Float or else R_Pir = "f64" or else R_Pir = "f32";
                     begin
                        if LTI.Is_Fixed and then not RTI.Is_Fixed and then not R_Is_Fl then
                           -- Fixed * Int or Fixed / Int
                           declare
                              L64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), L_Pir, False);
                              R64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (RV.Reg), R_Pir, RTI.Is_Unsigned);
                              Out64 : Unbounded_String;
                           begin
                              if Op = A_Multiply_Operator then
                                 Out64 := To_Unbounded_String (Emit_Checked_Signed_Arith (Ctx, "mul", "i64", L64, R64));
                              else
                                 declare
                                    Safe_R : constant String := Emit_Div_By_Zero_Guard (Ctx, "i64", L64, R64, True, True);
                                    D      : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxd");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, D & " = div_s.i64 " & L64 & ", " & Safe_R);
                                    Out64 := To_Unbounded_String (D);
                                 end;
                              end if;
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := Out_T;
                              Res.Pir_Type := To_Unbounded_String (OT_Pir);
                              Res.Align    := OTI.Align;
                              Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Out64), "i64", OT_Pir, False));
                              return Res;
                           end;
                        elsif not LTI.Is_Fixed and then not L_Is_Fl and then RTI.Is_Fixed and then Op = A_Multiply_Operator then
                           -- Int * Fixed
                           declare
                              L64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), L_Pir, LTI.Is_Unsigned);
                              R64   : constant String := Emit_Widen_To_I64 (Ctx, To_String (RV.Reg), R_Pir, False);
                              Out64 : constant String := Emit_Checked_Signed_Arith (Ctx, "mul", "i64", L64, R64);
                           begin
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := Out_T;
                              Res.Pir_Type := To_Unbounded_String (OT_Pir);
                              Res.Align    := OTI.Align;
                              Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Out64, "i64", OT_Pir, False));
                              return Res;
                           end;
                        else
                           -- Fixed * Fixed, Fixed / Fixed, or Fixed mixed with f64 (universal_real)
                           -- Exact 128-bit integer path when both operands and target are fixed-point
                           -- (avoids 53-bit f64 mantissa truncation on 64-bit fixed-point values > 2**53).
                           if LTI.Is_Fixed and then RTI.Is_Fixed and then OTI.Is_Fixed then
                              declare
                                 Sm_L  : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, LV.Ada_Type);
                                 Sm_R  : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, RV.Ada_Type);
                                 Sm_O  : constant A95_Univ.Univ_Real := Get_Fixed_Small_UR (Ctx, Out_T);
                                 Rat_U : constant A95_Univ.Univ_Real :=
                                   (if Op = A_Multiply_Operator
                                    then A95_Univ."/" (A95_Univ."*" (Sm_L, Sm_R), Sm_O)
                                    else A95_Univ."/" (A95_Univ."/" (Sm_L, Sm_R), Sm_O));
                              begin
                                 if A95_Univ.Fits_I64 (Rat_U.Num) and then A95_Univ.Fits_I64 (Rat_U.Den)
                                   and then A95_Univ.To_I64 (Rat_U.Num) > 0 and then A95_Univ.To_I64 (Rat_U.Den) > 0
                                 then
                                    declare
                                       L64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), L_Pir, False);
                                       R64  : constant String := Emit_Widen_To_I64 (Ctx, To_String (RV.Reg), R_Pir, False);
                                       L128 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxl");
                                       R128 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxr");
                                       Out64 : Unbounded_String;
                                    begin
                                       if Op = A_Divide_Operator and then Ctx.Enable_Checks then
                                          declare
                                             Z   : constant String := Emit_Int_Const (Ctx, 0, "i64", "z");
                                             IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "dz");
                                          begin
                                             Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.i64 " & R64 & ", " & Z);
                                             Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                                          end;
                                       end if;
                                       Pir_Emit.Emit_Inst (Ctx.E, L128 & " = sext.i128 " & L64);
                                       Pir_Emit.Emit_Inst (Ctx.E, R128 & " = sext.i128 " & R64);
                                       if Op = A_Multiply_Operator then
                                          declare
                                             P128 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxp");
                                          begin
                                             Pir_Emit.Emit_Inst (Ctx.E, P128 & " = mul.i128 " & L128 & ", " & R128);
                                             Out64 := To_Unbounded_String
                                               (Emit_Scale_I128_To_I64
                                                  (Ctx             => Ctx,
                                                   Val128          => P128,
                                                   Num             => A95_Univ.To_I64 (Rat_U.Num),
                                                   Den             => A95_Univ.To_I64 (Rat_U.Den),
                                                   Round_Half_Away => False,
                                                   Check_Overflow  => True,
                                                   Safe_Mul        => False));
                                          end;
                                       else
                                          declare
                                             N128   : constant String := Emit_I128_Const_S64 (Ctx, A95_Univ.To_I64 (Rat_U.Num), "fnum");
                                             D128   : constant String := Emit_I128_Const_S64 (Ctx, A95_Univ.To_I64 (Rat_U.Den), "fden");
                                             Num128 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxn");
                                             Den128 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxd");
                                             Q128   : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxq");
                                          begin
                                             Pir_Emit.Emit_Inst (Ctx.E, Num128 & " = mul.i128 " & L128 & ", " & N128);
                                             Pir_Emit.Emit_Inst (Ctx.E, Den128 & " = mul.i128 " & R128 & ", " & D128);
                                             Pir_Emit.Emit_Inst (Ctx.E, Q128   & " = div_s.i128 " & Num128 & ", " & Den128);
                                             Out64 := To_Unbounded_String
                                               (Emit_Scale_I128_To_I64
                                                  (Ctx             => Ctx,
                                                   Val128          => Q128,
                                                   Num             => 1,
                                                   Den             => 1,
                                                   Round_Half_Away => False,
                                                   Check_Overflow  => True));
                                          end;
                                       end if;
                                       Res.Kind     := EK_Scalar;
                                       Res.Ada_Type := Out_T;
                                       Res.Pir_Type := To_Unbounded_String (OT_Pir);
                                       Res.Align    := OTI.Align;
                                       Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Out64), "i64", OT_Pir, False));
                                       return Res;
                                    end;
                                 end if;
                              end;
                           end if;

                           declare
                              LSc  : Unbounded_String;
                              RSc  : Unbounded_String;
                              Comb : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxc");
                           begin
                              -- Convert LHS to unscaled f64 real value
                              if L_Is_Fl then
                                 if L_Pir = "f32" then
                                    declare
                                       LE : constant String := Pir_Emit.Next_Reg (Ctx.E, "lfe");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, LE & " = fpext.f64 " & To_String (LV.Reg));
                                       LSc := To_Unbounded_String (LE);
                                    end;
                                 else
                                    LSc := LV.Reg;
                                 end if;
                              elsif LTI.Is_Fixed then
                                 declare
                                    L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), L_Pir, False);
                                    LF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "lf");
                                    SLc : constant String := Emit_Float_Const (Ctx, Get_Fixed_Small_F64 (Ctx, LV.Ada_Type), "f64", "sl");
                                    LS  : constant String := Pir_Emit.Next_Reg (Ctx.E, "lsc");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, LF & " = sitofp.f64 " & L64);
                                    Pir_Emit.Emit_Inst (Ctx.E, LS & " = fmul.f64 " & LF & ", " & SLc);
                                    LSc := To_Unbounded_String (LS);
                                 end;
                              else
                                 declare
                                    L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (LV.Reg), L_Pir, LTI.Is_Unsigned);
                                    LF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "lf");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, LF & " = " & (if LTI.Is_Unsigned then "uitofp.f64 " else "sitofp.f64 ") & L64);
                                    LSc := To_Unbounded_String (LF);
                                 end;
                              end if;

                              -- Convert RHS to unscaled f64 real value (with divide-by-zero check)
                              if R_Is_Fl then
                                 if R_Pir = "f32" then
                                    declare
                                       RE : constant String := Pir_Emit.Next_Reg (Ctx.E, "rfe");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, RE & " = fpext.f64 " & To_String (RV.Reg));
                                       RSc := To_Unbounded_String (RE);
                                    end;
                                 else
                                    RSc := RV.Reg;
                                 end if;
                                 if Op = A_Divide_Operator and then Ctx.Enable_Checks then
                                    declare
                                       ZF  : constant String := Emit_Float_Const (Ctx, 0.0, "f64", "zf");
                                       IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "dzf");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = fcmp_oeq.f64 " & To_String (RSc) & ", " & ZF);
                                       Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                                    end;
                                 end if;
                              elsif RTI.Is_Fixed then
                                 declare
                                    R64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RV.Reg), R_Pir, False);
                                    RF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rf");
                                    SRc : constant String := Emit_Float_Const (Ctx, Get_Fixed_Small_F64 (Ctx, RV.Ada_Type), "f64", "sr");
                                    RS  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rsc");
                                 begin
                                    if Op = A_Divide_Operator and then Ctx.Enable_Checks then
                                       declare
                                          Z   : constant String := Emit_Int_Const (Ctx, 0, "i64", "z");
                                          IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "dz");
                                       begin
                                          Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.i64 " & R64 & ", " & Z);
                                          Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                                       end;
                                    end if;
                                    Pir_Emit.Emit_Inst (Ctx.E, RF & " = sitofp.f64 " & R64);
                                    Pir_Emit.Emit_Inst (Ctx.E, RS & " = fmul.f64 " & RF & ", " & SRc);
                                    RSc := To_Unbounded_String (RS);
                                 end;
                              else
                                 declare
                                    R64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (RV.Reg), R_Pir, RTI.Is_Unsigned);
                                    RF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rf");
                                 begin
                                    if Op = A_Divide_Operator and then Ctx.Enable_Checks then
                                       declare
                                          Z   : constant String := Emit_Int_Const (Ctx, 0, "i64", "z");
                                          IsZ : constant String := Pir_Emit.Next_Reg (Ctx.E, "dz");
                                       begin
                                          Pir_Emit.Emit_Inst (Ctx.E, IsZ & " = cmp_eq.i64 " & R64 & ", " & Z);
                                          Emit_Check_Fail_If (Ctx, IsZ, Constraint_Error_Tag (Ctx));
                                       end;
                                    end if;
                                    Pir_Emit.Emit_Inst (Ctx.E, RF & " = " & (if RTI.Is_Unsigned then "uitofp.f64 " else "sitofp.f64 ") & R64);
                                    RSc := To_Unbounded_String (RF);
                                 end;
                              end if;

                              if Op = A_Multiply_Operator then
                                 Pir_Emit.Emit_Inst (Ctx.E, Comb & " = fmul.f64 " & To_String (LSc) & ", " & To_String (RSc));
                              else
                                 Pir_Emit.Emit_Inst (Ctx.E, Comb & " = fdiv.f64 " & To_String (LSc) & ", " & To_String (RSc));
                              end if;

                              if OTI.Is_Fixed then
                                 declare
                                    SOi    : constant String := Emit_Float_Const (Ctx, 1.0 / Get_Fixed_Small_F64 (Ctx, Out_T), "f64", "soi");
                                    Scaled : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxo");
                                    Out64  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxi");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, Scaled & " = fmul.f64 " & Comb & ", " & SOi);
                                    Pir_Emit.Emit_Inst (Ctx.E, Out64 & " = fptosi.i64 " & Scaled);
                                    Res.Kind     := EK_Scalar;
                                    Res.Ada_Type := Out_T;
                                    Res.Pir_Type := To_Unbounded_String (OT_Pir);
                                    Res.Align    := OTI.Align;
                                    Res.Reg      := To_Unbounded_String (Emit_Int_Convert (Ctx, Out64, "i64", OT_Pir, False));
                                    return Res;
                                 end;
                              else
                                 Res.Kind     := EK_Scalar;
                                 Res.Ada_Type := Out_T;
                                 if OT_Pir = "f32" then
                                    declare
                                       FT : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxt");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, FT & " = fptrunc.f32 " & Comb);
                                       Res.Pir_Type := To_Unbounded_String ("f32");
                                       Res.Align    := 4;
                                       Res.Reg      := To_Unbounded_String (FT);
                                    end;
                                 else
                                    Res.Pir_Type := To_Unbounded_String ("f64");
                                    Res.Align    := 8;
                                    Res.Reg      := To_Unbounded_String (Comb);
                                 end if;
                                 return Res;
                              end if;
                           end;
                        end if;
                     end;
                  end if;

                  -- Common scalar type promotion for remaining binary ops
                  declare
                     Op_T : constant Node_Id := Pick_Type (Ctx, Op_T_Hint, Pick_Type (Ctx, LV.Ada_Type, RV.Ada_Type));
                     OTI  : constant Type_Info := Get_Type_Info (Ctx, Op_T);
                     Is_Rel : constant Boolean :=
                       Op in An_Equal_Operator | A_Not_Equal_Operator
                           | A_Less_Than_Operator | A_Less_Than_Or_Equal_Operator
                           | A_Greater_Than_Operator | A_Greater_Than_Or_Equal_Operator;
                     Is_Int_Arith : constant Boolean :=
                       Op in A_Plus_Operator | A_Minus_Operator | A_Multiply_Operator
                           | A_Divide_Operator | A_Rem_Operator | A_Mod_Operator;
                     Base_PT : constant String :=
                       (if OTI.Kind = TK_Scalar and then Length (OTI.Pir_Type) > 0
                        then To_String (OTI.Pir_Type)
                        elsif To_String (LV.Pir_Type) = "ptr" or else To_String (RV.Pir_Type) = "ptr"
                        then "ptr"
                        elsif LTI.Is_Float or else RTI.Is_Float
                        then (if To_String (LV.Pir_Type) = "f64" or else To_String (RV.Pir_Type) = "f64" then "f64" else "f32")
                        elsif Int_Bits_Of_Pir (To_String (LV.Pir_Type)) >= Int_Bits_Of_Pir (To_String (RV.Pir_Type))
                        then To_String (LV.Pir_Type)
                        else To_String (RV.Pir_Type));
                     Is_F : constant Boolean := (Base_PT = "f32") or else (Base_PT = "f64");
                     Is_P : constant Boolean := (Base_PT = "ptr");
                     -- 'Size-packed non-negative signed integers (e.g. Byte_U8/Word_U16) must perform
                     -- base-type signed arithmetic in a wider signed integer width (RM 3.5.4 / 4.5)!
                     L_Is_Uns : constant Boolean :=
                       LTI.Is_Unsigned and then To_String (LV.Pir_Type) = To_String (LTI.Pir_Type);
                     R_Is_Uns : constant Boolean :=
                       RTI.Is_Unsigned and then To_String (RV.Pir_Type) = To_String (RTI.Pir_Type);
                     Need_Signed_Widen : constant Boolean :=
                       not Is_F and then not Is_P and then not OTI.Is_Modular
                       and then ((Is_Int_Arith and then OTI.Is_Unsigned)
                                 or else (not OTI.Is_Float
                                          and then (Int_Bits_Of_Pir (To_String (LV.Pir_Type)) > Int_Bits_Of_Pir (Base_PT)
                                                    or else Int_Bits_Of_Pir (To_String (RV.Pir_Type)) > Int_Bits_Of_Pir (Base_PT))));
                     Max_Op_Bits : constant Natural :=
                       Natural'Max (Int_Bits_Of_Pir (Base_PT),
                                    Natural'Max (Int_Bits_Of_Pir (To_String (LV.Pir_Type)),
                                                 Int_Bits_Of_Pir (To_String (RV.Pir_Type))));
                     PT   : constant String :=
                       (if not Need_Signed_Widen then Base_PT
                        elsif Is_Int_Arith and then OTI.Is_Unsigned and then Max_Op_Bits < 32 then "i32"
                        elsif Is_Int_Arith and then OTI.Is_Unsigned and then Max_Op_Bits = 32
                          and then Int_Bits_Of_Pir (Base_PT) = 32 then "i64"
                        elsif Max_Op_Bits <= 16 then "i16"
                        elsif Max_Op_Bits <= 32 then "i32"
                        else "i64");
                     Is_U : constant Boolean :=
                       (if Need_Signed_Widen then False
                        else OTI.Is_Unsigned or else (L_Is_Uns and then R_Is_Uns));
                     L_R  : constant String :=
                       (if Is_P or else To_String (LV.Pir_Type) = PT then To_String (LV.Reg)
                        elsif Is_F then Emit_Typed_Scalar_Convert (Ctx, To_String (LV.Reg), LV.Ada_Type, To_String (LV.Pir_Type), Op_T, PT, False)
                        else Emit_Int_Convert (Ctx, To_String (LV.Reg), To_String (LV.Pir_Type), PT, L_Is_Uns));
                     R_R  : constant String :=
                       (if Is_P or else To_String (RV.Pir_Type) = PT then To_String (RV.Reg)
                        elsif Is_F then Emit_Typed_Scalar_Convert (Ctx, To_String (RV.Reg), RV.Ada_Type, To_String (RV.Pir_Type), Op_T, PT, False)
                        else Emit_Int_Convert (Ctx, To_String (RV.Reg), To_String (RV.Pir_Type), PT, R_Is_Uns));
                     pragma Unreferenced (Is_Rel);
                  begin
                     -- Relational / Equality operators -> i8 Boolean
                     if Op in An_Equal_Operator | A_Not_Equal_Operator
                            | A_Less_Than_Operator | A_Less_Than_Or_Equal_Operator
                            | A_Greater_Than_Operator | A_Greater_Than_Or_Equal_Operator
                     then
                        declare
                           CR : constant String := Pir_Emit.Next_Reg (Ctx.E, "cmp");
                           Inst : Unbounded_String;
                        begin
                           if Is_P then
                              case Op is
                                 when An_Equal_Operator => Inst := To_Unbounded_String ("cmp_eq.ptr");
                                 when A_Not_Equal_Operator => Inst := To_Unbounded_String ("cmp_ne.ptr");
                                 when A_Less_Than_Operator => Inst := To_Unbounded_String ("cmp_lt_u.ptr");
                                 when A_Less_Than_Or_Equal_Operator => Inst := To_Unbounded_String ("cmp_le_u.ptr");
                                 when A_Greater_Than_Operator => Inst := To_Unbounded_String ("cmp_gt_u.ptr");
                                 when others => Inst := To_Unbounded_String ("cmp_ge_u.ptr");
                              end case;
                           elsif Is_F then
                              case Op is
                                 when An_Equal_Operator => Inst := To_Unbounded_String ("fcmp_oeq." & PT);
                                 when A_Not_Equal_Operator => Inst := To_Unbounded_String ("fcmp_une." & PT);
                                 when A_Less_Than_Operator => Inst := To_Unbounded_String ("fcmp_olt." & PT);
                                 when A_Less_Than_Or_Equal_Operator => Inst := To_Unbounded_String ("fcmp_ole." & PT);
                                 when A_Greater_Than_Operator => Inst := To_Unbounded_String ("fcmp_ogt." & PT);
                                 when others => Inst := To_Unbounded_String ("fcmp_oge." & PT);
                              end case;
                           else
                              declare
                                 Sfx : constant String := (if Is_U then "_u." else "_s.");
                              begin
                                 case Op is
                                    when An_Equal_Operator => Inst := To_Unbounded_String ("cmp_eq." & PT);
                                    when A_Not_Equal_Operator => Inst := To_Unbounded_String ("cmp_ne." & PT);
                                    when A_Less_Than_Operator => Inst := To_Unbounded_String ("cmp_lt" & Sfx & PT);
                                    when A_Less_Than_Or_Equal_Operator => Inst := To_Unbounded_String ("cmp_le" & Sfx & PT);
                                    when A_Greater_Than_Operator => Inst := To_Unbounded_String ("cmp_gt" & Sfx & PT);
                                    when others => Inst := To_Unbounded_String ("cmp_ge" & Sfx & PT);
                                 end case;
                              end;
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, CR & " = " & To_String (Inst) & " " & L_R & ", " & R_R);
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := Bool_T;
                           Res.Pir_Type := To_Unbounded_String ("i8");
                           Res.Align    := 1;
                           Res.Reg      := To_Unbounded_String (CR);
                           return Res;
                        end;
                     end if;

                     -- Floating-point arithmetic
                     if Is_F then
                        declare
                           FR : constant String := Pir_Emit.Next_Reg (Ctx.E, "fp");
                           FOp : constant String :=
                             (case Op is
                                 when A_Plus_Operator     => "fadd.",
                                 when A_Minus_Operator    => "fsub.",
                                 when A_Multiply_Operator => "fmul.",
                                 when A_Divide_Operator   => "fdiv.",
                                 when others              => "fadd.");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, FR & " = " & FOp & PT & " " & L_R & ", " & R_R);
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := Op_T;
                           Res.Pir_Type := To_Unbounded_String (PT);
                           Res.Align    := OTI.Align;
                           Res.Reg      := To_Unbounded_String (FR);
                           return Res;
                        end;
                     end if;

                     -- Modular arithmetic & bitwise
                     if OTI.Is_Modular then
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := Op_T;
                        Res.Pir_Type := To_Unbounded_String (PT);
                        Res.Align    := OTI.Align;
                        case Op is
                           when A_Plus_Operator | A_Minus_Operator | A_Multiply_Operator
                              | An_And_Operator | An_Or_Operator | An_Xor_Operator =>
                              Res.Reg := To_Unbounded_String (Emit_Modular_Arith (Ctx, Op, PT, Op_T, L_R, R_R));
                           when A_Divide_Operator =>
                              declare
                                 Safe_R : constant String := Emit_Div_By_Zero_Guard (Ctx, PT, L_R, R_R, False, False);
                                 DR     : constant String := Pir_Emit.Next_Reg (Ctx.E, "udiv");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, DR & " = div_u." & PT & " " & L_R & ", " & Safe_R);
                                 Res.Reg := To_Unbounded_String (DR);
                              end;
                           when A_Rem_Operator | A_Mod_Operator =>
                              declare
                                 Safe_R : constant String := Emit_Div_By_Zero_Guard (Ctx, PT, L_R, R_R, False, False);
                                 RR     : constant String := Pir_Emit.Next_Reg (Ctx.E, "urem");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, RR & " = rem_u." & PT & " " & L_R & ", " & Safe_R);
                                 Res.Reg := To_Unbounded_String (RR);
                              end;
                           when others =>
                              Res.Reg := To_Unbounded_String (L_R);
                        end case;
                        return Res;
                     end if;

                     -- Signed integer & Boolean operators
                     Res.Kind     := EK_Scalar;
                     Res.Ada_Type := Op_T;
                     Res.Pir_Type := To_Unbounded_String (PT);
                     Res.Align    :=
                       (if Need_Signed_Widen then Natural'Max (1, Int_Bits_Of_Pir (PT) / 8)
                        else OTI.Align);
                     case Op is
                        when A_Plus_Operator =>
                           Res.Reg := To_Unbounded_String (Emit_Checked_Signed_Arith (Ctx, "add", PT, L_R, R_R));
                        when A_Minus_Operator =>
                           Res.Reg := To_Unbounded_String (Emit_Checked_Signed_Arith (Ctx, "sub", PT, L_R, R_R));
                        when A_Multiply_Operator =>
                           Res.Reg := To_Unbounded_String (Emit_Checked_Signed_Arith (Ctx, "mul", PT, L_R, R_R));
                        when A_Divide_Operator =>
                           declare
                              Safe_R : constant String := Emit_Div_By_Zero_Guard (Ctx, PT, L_R, R_R, True, True);
                              DR     : constant String := Pir_Emit.Next_Reg (Ctx.E, "sdiv");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, DR & " = div_s." & PT & " " & L_R & ", " & Safe_R);
                              Res.Reg := To_Unbounded_String (DR);
                           end;
                        when A_Rem_Operator | A_Mod_Operator =>
                           -- Guard b = 0 -> Constraint_Error; guard (INT_MIN, -1) -> 0 (never trap!)
                           declare
                              Safe_R : constant String := Emit_Div_By_Zero_Guard (Ctx, PT, L_R, R_R, True, False);
                              Bits   : constant Natural := Int_Bits_Of_Pir (PT);
                              Min_C  : constant String := Emit_Int_Const (Ctx, Signed_Min_For_Bits (Bits), PT, "imin");
                              Neg1   : constant String := Emit_Int_Const (Ctx, -1, PT, "m1");
                              One_C  : constant String := Emit_Int_Const (Ctx, 1, PT, "one");
                              Zero_C : constant String := Emit_Int_Const (Ctx, 0, PT, "z");
                              Is_Min : constant String := Pir_Emit.Next_Reg (Ctx.E, "im");
                              Is_M1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "m1c");
                              Spec   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sp");
                              Adj_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ar");
                              Raw_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "srem");
                              Rem_R  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rem");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, Is_Min & " = cmp_eq." & PT & " " & L_R & ", " & Min_C);
                              Pir_Emit.Emit_Inst (Ctx.E, Is_M1  & " = cmp_eq." & PT & " " & Safe_R & ", " & Neg1);
                              Pir_Emit.Emit_Inst (Ctx.E, Spec   & " = and.i8 " & Is_Min & ", " & Is_M1);
                              Pir_Emit.Emit_Inst (Ctx.E, Adj_R  & " = select." & PT & " " & Spec & ", " & One_C & ", " & Safe_R);
                              Pir_Emit.Emit_Inst (Ctx.E, Raw_R  & " = rem_s." & PT & " " & L_R & ", " & Adj_R);
                              Pir_Emit.Emit_Inst (Ctx.E, Rem_R  & " = select." & PT & " " & Spec & ", " & Zero_C & ", " & Raw_R);

                              if Op = A_Rem_Operator then
                                 Res.Reg := To_Unbounded_String (Rem_R);
                              else
                                 -- Ada mod: sign of divisor Safe_R!
                                 -- if rem /= 0 and (rem xor b) < 0 then rem + b else rem
                                 declare
                                    NZ    : constant String := Pir_Emit.Next_Reg (Ctx.E, "rnz");
                                    Xr    : constant String := Pir_Emit.Next_Reg (Ctx.E, "rx");
                                    Opp   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ropp");
                                    Need  : constant String := Pir_Emit.Next_Reg (Ctx.E, "rfix");
                                    Fixed : constant String := Pir_Emit.Next_Reg (Ctx.E, "rmf");
                                    Final : constant String := Pir_Emit.Next_Reg (Ctx.E, "smod");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, NZ    & " = cmp_ne." & PT & " " & Rem_R & ", " & Zero_C);
                                    Pir_Emit.Emit_Inst (Ctx.E, Xr    & " = xor." & PT & " " & Rem_R & ", " & Safe_R);
                                    Pir_Emit.Emit_Inst (Ctx.E, Opp   & " = cmp_lt_s." & PT & " " & Xr & ", " & Zero_C);
                                    Pir_Emit.Emit_Inst (Ctx.E, Need  & " = and.i8 " & NZ & ", " & Opp);
                                    Pir_Emit.Emit_Inst (Ctx.E, Fixed & " = add." & PT & " " & Rem_R & ", " & Safe_R);
                                    Pir_Emit.Emit_Inst (Ctx.E, Final & " = select." & PT & " " & Need & ", " & Fixed & ", " & Rem_R);
                                    Res.Reg := To_Unbounded_String (Final);
                                 end;
                              end if;
                           end;
                        when An_And_Operator =>
                           declare
                              BR : constant String := Pir_Emit.Next_Reg (Ctx.E, "band");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, BR & " = and." & PT & " " & L_R & ", " & R_R);
                              Res.Reg := To_Unbounded_String (BR);
                           end;
                        when An_Or_Operator =>
                           declare
                              BR : constant String := Pir_Emit.Next_Reg (Ctx.E, "bor");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, BR & " = or." & PT & " " & L_R & ", " & R_R);
                              Res.Reg := To_Unbounded_String (BR);
                           end;
                        when An_Xor_Operator =>
                           declare
                              BR : constant String := Pir_Emit.Next_Reg (Ctx.E, "bxor");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, BR & " = xor." & PT & " " & L_R & ", " & R_R);
                              Res.Reg := To_Unbounded_String (BR);
                           end;
                        when others =>
                           Res.Reg := To_Unbounded_String (L_R);
                     end case;
                     return Res;
                  end;
               end;
            end;
         end;
      end if;

      return Res;
   end Emit_Predefined_Op;

   -- =========================================================================
   -- Variable / Identifier / Constant Resolution
   -- =========================================================================

   function Lookup_Var (Ctx : in out Context; Def_Node : Node_Id; Found : out Boolean) return Var_Info is
      Decl : Node_Id;
   begin
      Found := False;
      if not Node_Valid (Def_Node) then
         return (others => <>);
      end if;

      if Ctx.Vars.Contains (Def_Node) then
         Found := True;
         return Ctx.Vars.Element (Def_Node);
      end if;

      Decl := Decl_Of_Def_Name (Def_Node);
      if Node_Valid (Decl) and then Ctx.Vars.Contains (Decl) then
         Found := True;
         return Ctx.Vars.Element (Decl);
      end if;

      -- Check if it's a deferred constant whose full view is registered
      if Node_Valid (Decl) and then Get_Node (Decl).Decl_Kind = A_Deferred_Constant_Declaration
        and then Node_Valid (Get_Node (Decl).Sem_Body)
      then
         declare
            Full_C : constant Node_Id := Get_Node (Decl).Sem_Body;
            Full_D : constant Node_Id := First_Def_Name (Full_C);
         begin
            if Ctx.Vars.Contains (Full_D) then
               Found := True;
               return Ctx.Vars.Element (Full_D);
            elsif Ctx.Vars.Contains (Full_C) then
               Found := True;
               return Ctx.Vars.Element (Full_C);
            end if;
         end;
      end if;

      -- Auto-register external package-level variable/constant from another compilation unit
      if Node_Valid (Decl)
        and then Get_Node (Decl).Decl_Kind in A_Variable_Declaration
                                            | A_Constant_Declaration
                                            | A_Deferred_Constant_Declaration
                                            | A_Single_Protected_Declaration
                                            | A_Single_Task_Declaration
      then
         declare
            DR   : constant Node_Rec := Get_Node (Decl);
            TU   : constant Unit_Id := DR.Unit;
         begin
            if Unit_Valid (TU) and then TU /= Ctx.Cur_Unit then
               declare
                  VT  : Node_Id := DR.Sem_Type;
                  TI  : Type_Info;
                  Sym : constant String := Global_Var_Sym (Ctx, Def_Node);
                  VI  : Var_Info;
               begin
                  if DR.Decl_Kind in A_Variable_Declaration | A_Constant_Declaration
                    and then Node_Valid (DR.C1)
                    and then Get_Node (DR.C1).Elem_Kind = A_Definition
                    and then Get_Node (DR.C1).Def_Kind = A_Subtype_Indication
                    and then Node_Valid (Get_Node (DR.C1).C2)
                  then
                     declare
                        Ind_TI : constant Type_Info := Get_Type_Info (Ctx, DR.C1);
                     begin
                        if Ind_TI.Kind in TK_Scalar | TK_Record | TK_Constrained_Array then
                           VT := DR.C1;
                        end if;
                     end;
                  end if;
                  if not Node_Valid (VT) then
                     if DR.Decl_Kind in A_Single_Protected_Declaration | A_Single_Task_Declaration then
                        VT := Decl;
                     else
                        VT := Resolve_Mark_Type (DR.C1);
                     end if;
                  end if;
                  TI := Get_Type_Info (Ctx, VT);
                  declare
                     STy : constant String := Elem_Storage_Pir_Type (Ctx, TI);
                  begin
                     Pir_Emit.Add_Global_Decl (Ctx.E, Sym, "extern " & Sym & " = global " & STy);
                     if TI.Kind = TK_Unconstrained_Array
                       or else (TI.Kind = TK_Constrained_Array and then TI.Is_Dynamic)
                     then
                        VI.Kind        := VK_Dyn_Array;
                        VI.Pir_Name    := To_Unbounded_String (Sym);
                        VI.Pir_Type    := To_Unbounded_String ("ptr");
                        VI.Has_Desc    := True;
                        VI.Desc_Global := To_Unbounded_String (Sym);
                     else
                        VI.Kind        := VK_Global;
                        VI.Pir_Name    := To_Unbounded_String (Sym);
                        VI.Pir_Type    := To_Unbounded_String (STy);
                     end if;
                     VI.Ada_Type := VT;
                     VI.Align    := Elem_Storage_Align (TI);
                     VI.NDims    := TI.NDims;
                     VI.Is_Volatile := DR.Is_Volatile;
                     VI.Is_Atomic   := DR.Is_Atomic;
                     Ctx.Vars.Include (Def_Node, VI);
                     Found := True;
                     return VI;
                  end;
               end;
            end if;
         end;
      end if;

      return (others => <>);
   end Lookup_Var;

   function Emit_Ident_Or_Ref
     (Ctx         : in out Context;
      Ref_Node    : Node_Id;
      Def_Node    : Node_Id;
      As_LValue   : Boolean;
      Target_Type : Node_Id) return Expr_Val
   is
      Res  : Expr_Val;
      Def  : constant Node_Id := Def_Node;
      Decl : Node_Id;
   begin
      if not Node_Valid (Def) then
         return Res;
      end if;

      Decl := Decl_Of_Def_Name (Def);
      if not Node_Valid (Decl) then
         Decl := Def;
      end if;

      declare
         DR : constant Node_Rec := Get_Node (Decl);
      begin
         -- 1. Enumeration literal
         if DR.Decl_Kind = An_Enumeration_Literal_Specification
           or else Get_Node (Def).Def_Name_Kind in A_Defining_Enumeration_Literal | A_Defining_Character_Literal
         then
            declare
               ET  : constant Node_Id := Pick_Type (Ctx, Get_Node (Ref_Node).Sem_Type, Target_Type);
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               PT  : constant String := (if ETI.Kind = TK_Scalar and then Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i8");
               Pos : constant Integer_64 := Lookup_Enum_Rep_For_Type (Ctx, ET, Def);
            begin
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := ET;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := Natural'Max (1, ETI.Align);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Pos, PT, "el"));
               return Res;
            end;
         end if;

         -- 2. Named number (constant integer or real)
         if DR.Decl_Kind in An_Integer_Number_Declaration | A_Real_Number_Declaration then
            declare
               ET  : constant Node_Id := Pick_Type (Ctx, Target_Type, Get_Node (Ref_Node).Sem_Type);
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
            begin
               if Ctx.Sem /= null and then Has_Sem (Decl) then
                  declare
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Decl);
                  begin
                     if SI.Has_Static_Val then
                        if SI.Static_Val.Kind = A95_Univ.SV_Int then
                           declare
                              PT   : constant String := (if ETI.Kind = TK_Scalar and then not ETI.Is_Float and then Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i64");
                              Bits : constant Natural := Int_Bits_Of_Pir (PT);
                              BI   : constant A95_Univ.Big_Int := SI.Static_Val.Int_Val;
                           begin
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := ET;
                              Res.Pir_Type := To_Unbounded_String (PT);
                              Res.Align    := Natural'Max (1, ETI.Align);
                              if ETI.Is_Unsigned then
                                 if A95_Univ.Fits_U64 (BI) and then A95_Univ.To_U64 (BI) <= Unsigned_Max_For_Bits (Bits) then
                                    Res.Reg := To_Unbounded_String (Emit_U64_Const (Ctx, A95_Univ.To_U64 (BI), PT, "nu"));
                                 else
                                    Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                                    Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "nu"));
                                 end if;
                              else
                                 if A95_Univ.Fits_I64 (BI)
                                   and then A95_Univ.To_I64 (BI) >= Signed_Min_For_Bits (Bits)
                                   and then A95_Univ.To_I64 (BI) <= Signed_Max_For_Bits (Bits)
                                 then
                                    Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (BI), PT, "ni"));
                                 else
                                    Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                                    Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "ni"));
                                 end if;
                              end if;
                              return Res;
                           end;
                        elsif SI.Static_Val.Kind = A95_Univ.SV_Real then
                           if ETI.Is_Fixed then
                              return Emit_Fixed_Real_Const (Ctx, SI.Static_Val.Real_Val, ET, ETI, "nf");
                           else
                              declare
                                 FV : constant IEEE_Float_64 := A95_Univ.To_F64 (SI.Static_Val.Real_Val);
                                 PT : constant String := (if ETI.Is_Float then To_String (ETI.Pir_Type) else "f64");
                              begin
                                 Res.Kind     := EK_Scalar;
                                 Res.Ada_Type := ET;
                                 Res.Pir_Type := To_Unbounded_String (PT);
                                 Res.Align    := (if PT = "f32" then 4 else 8);
                                 Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, FV, PT, "nr"));
                                 return Res;
                              end;
                           end if;
                        end if;
                     end if;
                  end;
               end if;
               if Node_Valid (DR.C2) then
                  return Emit_Expr (Ctx, DR.C2, ET);
               end if;
            end;
         end if;

         -- 3. Parameterless function call
         if not As_LValue
           and then DR.Decl_Kind in A_Function_Declaration
                                  | A_Function_Body_Declaration
                                  | A_Function_Renaming_Declaration
                                  | A_Formal_Function_Declaration
                                  | A_Function_Body_Stub
                                  | A_Function_Instantiation
         then
            return A95_CG_Expr.Call.Emit_Subp_Call (Ctx, Ref_Node, Is_Func => True);
         end if;

         -- 4. Protected component / discriminant inside protected body
         if DR.Decl_Kind in A_Component_Declaration | A_Discriminant_Specification
           and then Length (Ctx.Cur_Prot_Reg) > 0
         then
            declare
               -- Find enclosing protected type declaration
               Cur : Node_Id := Decl;
               Prot_T : Node_Id := Nil_Node_Id;
            begin
               while Node_Valid (Cur) loop
                  declare
                     PR : constant Node_Rec := Get_Node (Cur);
                  begin
                     if PR.Elem_Kind = A_Declaration
                       and then PR.Decl_Kind in A_Protected_Type_Declaration | A_Single_Protected_Declaration
                     then
                        Prot_T := Cur;
                        exit;
                     end if;
                     Cur := PR.Parent;
                  end;
               end loop;

               if Node_Valid (Prot_T) then
                  declare
                     PTI : constant Type_Info := Get_Type_Info (Ctx, Prot_T);
                     Key : constant Unsigned_64 := Make_Pair_Key (Prot_T, Def);
                     K2  : constant Unsigned_64 := Make_Pair_Key (Prot_T, Decl);
                     FE  : Field_Entry;
                     CT  : Node_Id := Resolve_Mark_Type (DR.C1);
                     CTI : Type_Info;
                     FP  : constant String := Pir_Emit.Next_Reg (Ctx.E, "pf");
                  begin
                     -- Preserve inline range/index/discriminant constraints on protected components
                     -- (e.g. `TC_Current_Exception : Integer range 0 .. 3`) so assignments check them!
                     if DR.Decl_Kind = A_Component_Declaration and then Node_Valid (DR.C1) then
                        declare
                           Sub : Node_Id := DR.C1;
                        begin
                           if Get_Node (Sub).Elem_Kind = A_Definition
                             and then Get_Node (Sub).Def_Kind = A_Component_Definition
                             and then Node_Valid (Get_Node (Sub).C1)
                           then
                              Sub := Get_Node (Sub).C1;
                           end if;
                           if Node_Valid (Sub)
                             and then Get_Node (Sub).Elem_Kind = A_Definition
                             and then Get_Node (Sub).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (Sub).C2)
                           then
                              CT := Sub;
                           end if;
                        end;
                     end if;
                     CTI := Get_Type_Info (Ctx, CT);
                     if Ctx.Fields.Contains (Key) then
                        FE := Ctx.Fields.Element (Key);
                     elsif Ctx.Fields.Contains (K2) then
                        FE := Ctx.Fields.Element (K2);
                     end if;
                     Pir_Emit.Emit_Inst
                       (Ctx.E,
                        FP & " = field_ptr " & To_String (PTI.Pir_Type) & ", "
                        & To_String (Ctx.Cur_Prot_Reg) & ", " & Pir_Emit.Img (FE.Field_Idx));
                     if As_LValue or else CTI.Kind /= TK_Scalar then
                        Res.Kind     := (if CTI.Kind = TK_Fat_Subp then EK_Fat_Subp else EK_Addr);
                        Res.Reg      := To_Unbounded_String (FP);
                        Res.Pir_Type := CTI.Pir_Type;
                        Res.Ada_Type := CT;
                        Res.Align    := Elem_Storage_Align (CTI);
                        return Res;
                     else
                        declare
                           LV : constant String := Pir_Emit.Next_Reg (Ctx.E, "pv");
                        begin
                           Pir_Emit.Emit_Inst
                             (Ctx.E,
                              LV & " = load." & To_String (CTI.Pir_Type) & " " & FP
                              & ", align " & Pir_Emit.Img (CTI.Align));
                           Res.Kind     := EK_Scalar;
                           Res.Reg      := To_Unbounded_String (LV);
                           Res.Pir_Type := CTI.Pir_Type;
                           Res.Ada_Type := CT;
                           Res.Align    := CTI.Align;
                           return Res;
                        end;
                     end if;
                  end;
               end if;
            end;
         end if;

         -- 5. Static constant (from predefined packages like Latin_1, Standard.ASCII, Real_Time, etc.)
         if not As_LValue
           and then DR.Decl_Kind in A_Constant_Declaration | A_Deferred_Constant_Declaration
           and then not Ctx.Vars.Contains (Def)
           and then not Ctx.Vars.Contains (Decl)
         then
            declare
               Check_Decl : Node_Id := Decl;
            begin
               if DR.Decl_Kind = A_Deferred_Constant_Declaration and then Node_Valid (DR.Sem_Body) then
                  Check_Decl := DR.Sem_Body;
               end if;
               if Ctx.Sem /= null and then Has_Sem (Check_Decl) then
                  declare
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Check_Decl);
                     CT : constant Node_Id := Pick_Type (Ctx, Get_Node (Ref_Node).Sem_Type, Target_Type);
                     CTI : constant Type_Info := Get_Type_Info (Ctx, CT);
                  begin
                     if SI.Has_Static_Val and then CTI.Kind = TK_Scalar then
                        if SI.Static_Val.Kind = A95_Univ.SV_Int and then A95_Univ.Fits_I64 (SI.Static_Val.Int_Val) then
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := CT;
                           Res.Pir_Type := CTI.Pir_Type;
                           Res.Align    := CTI.Align;
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (SI.Static_Val.Int_Val), To_String (CTI.Pir_Type), "sc"));
                           return Res;
                        elsif SI.Static_Val.Kind = A95_Univ.SV_Enum then
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := CT;
                           Res.Pir_Type := CTI.Pir_Type;
                           Res.Align    := CTI.Align;
                           Res.Reg      := To_Unbounded_String
                             (Emit_Int_Const (Ctx, Lookup_Enum_Rep_By_Pos (Ctx, CT, SI.Static_Val.Enum_Pos), To_String (CTI.Pir_Type), "se"));
                           return Res;
                        elsif SI.Static_Val.Kind = A95_Univ.SV_Real then
                           if CTI.Is_Fixed then
                              return Emit_Fixed_Real_Const (Ctx, SI.Static_Val.Real_Val, CT, CTI, "sf");
                           else
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := CT;
                              Res.Pir_Type := CTI.Pir_Type;
                              Res.Align    := CTI.Align;
                              Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, A95_Univ.To_F64 (SI.Static_Val.Real_Val), To_String (CTI.Pir_Type), "sf"));
                              return Res;
                           end if;
                        end if;
                     end if;
                  end;
               end if;
               -- If constant from a predefined RTL unit has an initializer expression, evaluate it directly
               if Unit_Valid (Get_Node (Check_Decl).Unit)
                 and then Get_Unit (Get_Node (Check_Decl).Unit).Origin = A_Predefined_Unit
                 and then Node_Valid (Get_Node (Check_Decl).C2)
               then
                  return Emit_Expr (Ctx, Get_Node (Check_Decl).C2, Pick_Type (Ctx, Get_Node (Ref_Node).Sem_Type, Target_Type));
               end if;
            end;
         end if;

         -- 5b. Object renaming of a record bitfield or bit-packed array element
         -- (Var_Info only stores a byte ptr, so re-evaluate the renamed component/element
         --  to preserve Is_Bitfield / Bit_Off / Bit_Size / Is_Bit_Packed / Bit_Idx_Reg!)
         if DR.Decl_Kind = An_Object_Renaming_Declaration and then Node_Valid (DR.C2) then
            declare
               Ren_E : constant Node_Id  := DR.C2;
               Ren_R : constant Node_Rec := Get_Node (Ren_E);
            begin
               if Ren_R.Elem_Kind = An_Expression
                 and then Ren_R.Expr_Kind = An_Indexed_Component
                 and then Node_Valid (Ren_R.C1)
                 and then Node_Valid (Get_Node (Ren_R.C1).Sem_Type)
                 and then Get_Type_Info (Ctx, Get_Node (Ren_R.C1).Sem_Type).Is_Bit_Packed
               then
                  if As_LValue then
                     return Emit_LValue (Ctx, Ren_E);
                  else
                     return Emit_Expr (Ctx, Ren_E, Target_Type);
                  end if;
               elsif Ren_R.Elem_Kind = An_Expression
                 and then Ren_R.Expr_Kind = A_Selected_Component
                 and then Node_Valid (Ren_R.C1)
                 and then Node_Valid (Get_Node (Ren_R.C1).Sem_Type)
               then
                  declare
                     CDef  : Node_Id := Ren_R.Sem_Def;
                     CDecl : Node_Id;
                  begin
                     if not Node_Valid (CDef) and then Node_Valid (Ren_R.C2) then
                        CDef := Get_Node (Ren_R.C2).Sem_Def;
                     end if;
                     CDecl := (if Node_Valid (CDef) then Decl_Of_Def_Name (CDef) else Nil_Node_Id);
                     if Node_Valid (CDecl)
                       and then Get_Node (CDecl).Decl_Kind in A_Component_Declaration | A_Discriminant_Specification
                     then
                        declare
                           Rec_T    : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Get_Node (Ren_R.C1).Sem_Type));
                           Dummy_TI : constant Type_Info := Get_Type_Info (Ctx, Rec_T);
                           K        : constant Unsigned_64 := Make_Pair_Key (Rec_T, CDef);
                        begin
                           pragma Unreferenced (Dummy_TI);
                           if Ctx.Fields.Contains (K) and then Ctx.Fields.Element (K).Has_Explicit_Offset then
                              if As_LValue then
                                 return Emit_LValue (Ctx, Ren_E);
                              else
                                 return Emit_Expr (Ctx, Ren_E, Target_Type);
                              end if;
                           end if;
                           -- Preserve constrained component subtype (e.g. P : Arr_Acc (1 .. Len)
                           -- or V : Integer range 1 .. N) through object renaming / generic formal in out!
                           if As_LValue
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
                                    return Emit_LValue (Ctx, Ren_E);
                                 end if;
                              end;
                           end if;
                        end;
                     end if;
                  end;
               end if;
            end;
         end if;

         -- 6. Variable / Parameter / Loop Parameter / Constant in Ctx.Vars
         declare
            Found : Boolean;
            V     : constant Var_Info := Lookup_Var (Ctx, Def, Found);
         begin
            if not Found then
               -- RM 8.6(17): Current task instance inside task body (including private/derived task types)
               if Length (Ctx.Cur_Task_Reg) > 0
                 and then (DR.Decl_Kind in A_Task_Type_Declaration | A_Single_Task_Declaration
                           or else Is_Task_Type (Decl))
               then
                  Res.Kind     := EK_Scalar;
                  Res.Reg      := Ctx.Cur_Task_Reg;
                  Res.Ada_Type := Decl;
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Align    := 8;
                  return Res;
               end if;
               return Res;
            end if;

            declare
               VT  : constant Node_Id := Pick_Type (Ctx, V.Ada_Type, Get_Node (Ref_Node).Sem_Type);
               VTI : constant Type_Info := Get_Type_Info (Ctx, VT);
            begin
               if V.Kind = VK_Const_Int and then not As_LValue then
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := VT;
                  Res.Pir_Type := V.Pir_Type;
                  Res.Align    := V.Align;
                  Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, V.Const_I64, To_String (V.Pir_Type), "ci"));
                  return Res;
               elsif V.Kind = VK_Const_Float and then not As_LValue then
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := VT;
                  Res.Pir_Type := V.Pir_Type;
                  Res.Align    := V.Align;
                  Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, V.Const_F64, To_String (V.Pir_Type), "cf"));
                  return Res;
               elsif V.Kind = VK_Param_Val and then not As_LValue then
                  if Node_Valid (V.Owner_Subp)
                    and then V.Owner_Subp /= Ctx.Cur_Subp_Node
                    and then V.Captured_Slot >= 0
                  then
                     declare
                        Addr : constant String := Emit_Var_Addr (Ctx, V);
                        LV   : constant String := Pir_Emit.Next_Reg (Ctx.E, "cv");
                     begin
                        Pir_Emit.Emit_Inst
                          (Ctx.E, LV & " = load." & To_String (V.Pir_Type) & " " & Addr
                           & ", align " & Pir_Emit.Img (Natural'Max (1, V.Align)));
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := VT;
                        Res.Pir_Type := V.Pir_Type;
                        Res.Align    := V.Align;
                        Res.Reg      := To_Unbounded_String (LV);
                        return Res;
                     end;
                  end if;
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := VT;
                  Res.Pir_Type := V.Pir_Type;
                  Res.Align    := V.Align;
                  Res.Reg      := V.Pir_Name;
                  return Res;
               elsif V.Kind in VK_Uncon_Array_Param | VK_Dyn_Array
                 or else VTI.Kind = TK_Unconstrained_Array
                 or else (VTI.Kind = TK_Constrained_Array and then VTI.Is_Dynamic)
               then
                  if V.Kind = VK_Uncon_Array_Param
                    and then Length (V.First_Regs (1)) > 0
                    and then (not Node_Valid (V.Owner_Subp) or else V.Owner_Subp = Ctx.Cur_Subp_Node)
                  then
                     Res.Kind       := EK_Slice;
                     Res.Reg        := V.Pir_Name;
                     Res.Ada_Type   := VT;
                     Res.Pir_Type   := To_Unbounded_String ("ptr");
                     Res.Align      := V.Align;
                     Res.NDims      := V.NDims;
                     Res.First_Regs := V.First_Regs;
                     Res.Last_Regs  := V.Last_Regs;
                     return Res;
                  elsif V.Has_Desc or else V.Kind in VK_Uncon_Array_Param | VK_Dyn_Array then
                     declare
                        Desc_P : constant String := Emit_Var_Addr (Ctx, V);
                     begin
                        A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, Desc_P, VT, Res);
                        return Res;
                     end;
                  else
                     Res.Kind       := EK_Slice;
                     Res.Reg        := To_Unbounded_String (Emit_Var_Addr (Ctx, V));
                     Res.Ada_Type   := VT;
                     Res.Pir_Type   := V.Pir_Type;
                     Res.Align      := V.Align;
                     Res.NDims      := V.NDims;
                     Res.First_Regs := V.First_Regs;
                     Res.Last_Regs  := V.Last_Regs;
                     return Res;
                  end if;
               end if;

               declare
                  Addr : constant String := Emit_Var_Addr (Ctx, V);
               begin
                  if As_LValue then
                     Res.Kind     := (if VTI.Kind = TK_Fat_Subp then EK_Fat_Subp else EK_Addr);
                     Res.Reg      := To_Unbounded_String (Addr);
                     Res.Ada_Type := VT;
                     Res.Pir_Type := VTI.Pir_Type;
                     Res.Align    := Elem_Storage_Align (VTI);
                     return Res;
                  elsif VTI.Kind = TK_Scalar or else VTI.Kind = TK_Task then
                     declare
                        PT   : constant String := (if VTI.Kind = TK_Task then "ptr" else To_String (VTI.Pir_Type));
                        Aln  : constant Natural := Natural'Max (1, VTI.Align);
                        LV   : constant String := Pir_Emit.Next_Reg (Ctx.E, "v");
                     begin
                        if V.Is_Atomic then
                           Pir_Emit.Emit_Inst (Ctx.E, LV & " = atomic_load." & PT & " " & Addr & " [seq_cst]");
                        elsif V.Is_Volatile then
                           Pir_Emit.Emit_Inst
                             (Ctx.E, LV & " = load." & PT & " " & Addr & ", align " & Pir_Emit.Img (Aln) & " [volatile]");
                        else
                           Pir_Emit.Emit_Inst
                             (Ctx.E, LV & " = load." & PT & " " & Addr & ", align " & Pir_Emit.Img (Aln));
                        end if;
                        Res.Kind     := EK_Scalar;
                        Res.Reg      := To_Unbounded_String (LV);
                        Res.Ada_Type := VT;
                        Res.Pir_Type := To_Unbounded_String (PT);
                        Res.Align    := Aln;
                        return Res;
                     end;
                  elsif VTI.Kind = TK_Fat_Subp then
                     Res.Kind     := EK_Fat_Subp;
                     Res.Reg      := To_Unbounded_String (Addr);
                     Res.Ada_Type := VT;
                     Res.Pir_Type := To_Unbounded_String ("@AdaFatSubp");
                     Res.Align    := 8;
                     return Res;
                  else
                     Res.Kind     := EK_Addr;
                     Res.Reg      := To_Unbounded_String (Addr);
                     Res.Ada_Type := VT;
                     Res.Pir_Type := VTI.Pir_Type;
                     Res.Align    := Elem_Storage_Align (VTI);
                     return Res;
                  end if;
               end;
            end;
         end;
      end;
   end Emit_Ident_Or_Ref;

   function Is_Package_Or_Expanded_Ref (Node : Node_Id) return Boolean is
      R   : constant Node_Rec := Get_Node (Node);
      Def : Node_Id := R.Sem_Def;
   begin
      if not Node_Valid (Def) and then Node_Valid (R.C2) then
         Def := Get_Node (R.C2).Sem_Def;
      end if;
      if Node_Valid (Def) then
         declare
            Decl : constant Node_Id := Decl_Of_Def_Name (Def);
         begin
            if Node_Valid (Decl) then
               if Get_Node (Decl).Decl_Kind in A_Component_Declaration | A_Discriminant_Specification then
                  return False;
               else
                  return True;
               end if;
            end if;
         end;
      end if;
      -- Also check if prefix itself denotes a package or subprogram/block scope
      if Node_Valid (R.C1) then
         declare
            PDef : Node_Id := Get_Node (R.C1).Sem_Def;
         begin
            if not Node_Valid (PDef) and then Get_Node (R.C1).Expr_Kind = A_Selected_Component
              and then Node_Valid (Get_Node (R.C1).C2)
            then
               PDef := Get_Node (Get_Node (R.C1).C2).Sem_Def;
            end if;
            if Node_Valid (PDef) then
               declare
                  PDecl : constant Node_Id := Decl_Of_Def_Name (PDef);
               begin
                  if Node_Valid (PDecl)
                    and then Get_Node (PDecl).Decl_Kind in A_Package_Declaration
                                                         | A_Package_Body_Declaration
                                                         | A_Package_Renaming_Declaration
                                                         | A_Package_Instantiation
                                                         | A_Procedure_Body_Declaration
                                                         | A_Function_Body_Declaration
                  then
                     return True;
                  end if;
               end;
            end if;
         end;
      end if;
      return False;
   end Is_Package_Or_Expanded_Ref;

   -- =========================================================================
   -- Pure Unlimited-Precision Universal-Integer Folding (no Sem_Error side effects)
   -- =========================================================================

   function Try_Fold_Univ_Int
     (Ctx   : Context;
      N     : Node_Id;
      Val   : out A95_Univ.Big_Int;
      Depth : Natural := 0) return Boolean
   is
      use A95_Univ;
      NR : Node_Rec;
   begin
      Val := Zero;
      if not Node_Valid (N) or else Depth > 32 then
         return False;
      end if;
      NR := Get_Node (N);
      if NR.Elem_Kind /= An_Expression then
         return False;
      end if;

      case NR.Expr_Kind is
         when A_Parenthesized_Expression =>
            return Try_Fold_Univ_Int (Ctx, NR.C1, Val, Depth + 1);

         when An_Integer_Literal =>
            if Ctx.Sem /= null and then Has_Sem (N) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, N);
               begin
                  if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Int then
                     Val := SI.Static_Val.Int_Val;
                     return True;
                  end if;
               end;
            end if;
            declare
               Ok : Boolean := False;
            begin
               Parse_Ada_Int (Name_Text (NR.Name), Val, Ok);
               return Ok;
            end;

         when An_Identifier | A_Selected_Component =>
            if Ctx.Sem /= null and then Has_Sem (N) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, N);
               begin
                  if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Int then
                     Val := SI.Static_Val.Int_Val;
                     return True;
                  end if;
               end;
            end if;
            declare
               Def : Node_Id := NR.Sem_Def;
            begin
               if not Node_Valid (Def) and then NR.Expr_Kind = A_Selected_Component and then Node_Valid (NR.C2) then
                  Def := Get_Node (NR.C2).Sem_Def;
               end if;
               if Node_Valid (Def) then
                  declare
                     Decl : constant Node_Id := Decl_Of_Def_Name (Def);
                  begin
                     if Node_Valid (Decl) and then Get_Node (Decl).Decl_Kind = An_Integer_Number_Declaration then
                        if Ctx.Sem /= null and then Has_Sem (Def) then
                           declare
                              SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Def);
                           begin
                              if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Int then
                                 Val := SI.Static_Val.Int_Val;
                                 return True;
                              end if;
                           end;
                        end if;
                        if Ctx.Sem /= null and then Has_Sem (Decl) then
                           declare
                              SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Decl);
                           begin
                              if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Int then
                                 Val := SI.Static_Val.Int_Val;
                                 return True;
                              end if;
                           end;
                        end if;
                        return Try_Fold_Univ_Int (Ctx, Get_Node (Decl).C2, Val, Depth + 1);
                     end if;
                  end;
               end if;
            end;
            return False;

         when A_Function_Call =>
            if not Is_Predefined_Op_Call (N) then
               return False;
            end if;
            declare
               Op    : constant Asis.Operator_Kinds := Resolve_Predefined_Op_Kind (N);
               Num_A : constant Natural := List_Length (NR.L1);
               V1    : Big_Int;
               V2    : Big_Int;
            begin
               if Num_A = 1 then
                  if not Try_Fold_Univ_Int (Ctx, Get_Node (List_Item (NR.L1, 1)).C2, V1, Depth + 1) then
                     return False;
                  end if;
                  case Op is
                     when A_Unary_Plus_Operator | A_Plus_Operator =>
                        Val := V1;
                        return True;
                     when A_Unary_Minus_Operator | A_Minus_Operator =>
                        Val := -V1;
                        return True;
                     when An_Abs_Operator =>
                        Val := abs V1;
                        return True;
                     when others =>
                        return False;
                  end case;
               elsif Num_A = 2 and then not Is_Concrete_Type (Ctx, NR.Sem_Type) then
                  if not Try_Fold_Univ_Int (Ctx, Get_Node (List_Item (NR.L1, 1)).C2, V1, Depth + 1)
                    or else not Try_Fold_Univ_Int (Ctx, Get_Node (List_Item (NR.L1, 2)).C2, V2, Depth + 1)
                  then
                     return False;
                  end if;
                  case Op is
                     when A_Plus_Operator =>
                        Val := V1 + V2;
                        return True;
                     when A_Minus_Operator =>
                        Val := V1 - V2;
                        return True;
                     when A_Multiply_Operator =>
                        Val := V1 * V2;
                        return True;
                     when A_Divide_Operator =>
                        if Is_Zero (V2) then
                           return False;
                        end if;
                        Val := V1 / V2;
                        return True;
                     when A_Rem_Operator =>
                        if Is_Zero (V2) then
                           return False;
                        end if;
                        Val := V1 rem V2;
                        return True;
                     when A_Mod_Operator =>
                        if Is_Zero (V2) then
                           return False;
                        end if;
                        Val := V1 mod V2;
                        return True;
                     when An_Exponentiate_Operator =>
                        if Is_Neg (V2) then
                           return False;
                        elsif V1 = One then
                           Val := One;
                           return True;
                        elsif Is_Zero (V1) then
                           Val := (if Is_Zero (V2) then One else Zero);
                           return True;
                        elsif V1 = -One then
                           Val := (if Is_Zero (V2 rem From_I64 (2)) then One else -One);
                           return True;
                        elsif Fits_I64 (V2) and then To_I64 (V2) <= 4096 then
                           Val := V1 ** Natural (To_I64 (V2));
                           return True;
                        else
                           return False;
                        end if;
                     when others =>
                        return False;
                  end case;
               end if;
            end;
            return False;

         when An_Attribute_Reference =>
            -- RM 4.9(7): Array or object 'First / 'Last / 'Length are not static;
            -- do not fold stale bounds on generic formal objects or constrained arrays.
            if NR.Attr_Kind in A_Size_Attribute | A_Fore_Attribute | A_Length_Attribute then
               return False;
            elsif NR.Attr_Kind in A_First_Attribute | A_Last_Attribute and then Node_Valid (NR.C1) then
               declare
                  PR   : constant Node_Rec := Get_Node (NR.C1);
                  Def  : Node_Id := PR.Sem_Def;
                  Decl : Node_Id := Nil_Node_Id;
               begin
                  if not Node_Valid (Def) and then PR.Expr_Kind = A_Selected_Component
                    and then Node_Valid (PR.C2)
                  then
                     Def := Get_Node (PR.C2).Sem_Def;
                  end if;
                  if Node_Valid (Def) then
                     Decl := Decl_Of_Def_Name (Def);
                  end if;
                  if (Node_Valid (PR.Sem_Type) and then Is_Array (PR.Sem_Type))
                    or else (Node_Valid (Decl)
                             and then Get_Node (Decl).Elem_Kind = A_Declaration
                             and then Get_Node (Decl).Decl_Kind in
                               A_Variable_Declaration
                               | A_Constant_Declaration
                               | A_Deferred_Constant_Declaration
                               | An_Object_Renaming_Declaration
                               | A_Parameter_Specification
                               | A_Formal_Object_Declaration)
                  then
                     return False;
                  end if;
               end;
            end if;
            if Ctx.Sem /= null and then Has_Sem (N) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, N);
               begin
                  if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Int then
                     Val := SI.Static_Val.Int_Val;
                     return True;
                  end if;
               end;
            end if;
            if NR.Attr_Kind = A_Modulus_Attribute and then Ctx.Sem /= null and then Node_Valid (NR.C1) then
               declare
                  MT  : constant Node_Id := Resolve_Mark_Type (NR.C1);
                  FT  : constant Node_Id := (if Node_Valid (MT) then Full_Type_Decl (Base_Type_Decl (MT)) else Nil_Node_Id);
                  RT  : constant Node_Id := (if Node_Valid (MT) then Full_Type_Decl (Root_Type_Decl (MT)) else Nil_Node_Id);
               begin
                  if Node_Valid (FT) and then Has_Sem (FT) and then Get_Sem (Ctx.Sem.all, FT).Has_Modulus then
                     Val := Get_Sem (Ctx.Sem.all, FT).Modulus;
                     return True;
                  elsif Node_Valid (RT) and then Has_Sem (RT) and then Get_Sem (Ctx.Sem.all, RT).Has_Modulus then
                     Val := Get_Sem (Ctx.Sem.all, RT).Modulus;
                     return True;
                  end if;
               end;
            end if;
            return False;

         when others =>
            return False;
      end case;
   end Try_Fold_Univ_Int;

   function Try_Fold_Univ_Real
     (Ctx   : Context;
      N     : Node_Id;
      Val   : out A95_Univ.Univ_Real;
      Depth : Natural := 0) return Boolean
   is
      use A95_Univ;
      NR : Node_Rec;
   begin
      Val := Real_Zero;
      if not Node_Valid (N) or else Depth > 32 then
         return False;
      end if;
      NR := Get_Node (N);
      if NR.Elem_Kind /= An_Expression then
         return False;
      end if;

      case NR.Expr_Kind is
         when A_Parenthesized_Expression =>
            return Try_Fold_Univ_Real (Ctx, NR.C1, Val, Depth + 1);

         when A_Real_Literal =>
            if Ctx.Sem /= null and then Has_Sem (N) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, N);
               begin
                  if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Real then
                     Val := SI.Static_Val.Real_Val;
                     return True;
                  end if;
               end;
            end if;
            declare
               Ok : Boolean := False;
            begin
               Parse_Ada_Real (Name_Text (NR.Name), Val, Ok);
               return Ok;
            end;

         when An_Identifier | A_Selected_Component =>
            if Ctx.Sem /= null and then Has_Sem (N) then
               declare
                  SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, N);
               begin
                  if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Real then
                     Val := SI.Static_Val.Real_Val;
                     return True;
                  end if;
               end;
            end if;
            declare
               Def : Node_Id := NR.Sem_Def;
            begin
               if not Node_Valid (Def) and then NR.Expr_Kind = A_Selected_Component and then Node_Valid (NR.C2) then
                  Def := Get_Node (NR.C2).Sem_Def;
               end if;
               if Node_Valid (Def) then
                  declare
                     Decl : constant Node_Id := Decl_Of_Def_Name (Def);
                  begin
                     if Node_Valid (Decl) and then Get_Node (Decl).Decl_Kind = A_Real_Number_Declaration then
                        if Ctx.Sem /= null and then Has_Sem (Def) then
                           declare
                              SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Def);
                           begin
                              if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Real then
                                 Val := SI.Static_Val.Real_Val;
                                 return True;
                              end if;
                           end;
                        end if;
                        if Ctx.Sem /= null and then Has_Sem (Decl) then
                           declare
                              SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Decl);
                           begin
                              if SI.Has_Static_Val and then SI.Static_Val.Kind = SV_Real then
                                 Val := SI.Static_Val.Real_Val;
                                 return True;
                              end if;
                           end;
                        end if;
                        return Try_Fold_Univ_Real (Ctx, Get_Node (Decl).C2, Val, Depth + 1);
                     end if;
                  end;
               end if;
            end;
            return False;

         when A_Function_Call =>
            if not Is_Predefined_Op_Call (N) or else Is_Concrete_Type (Ctx, NR.Sem_Type) then
               return False;
            end if;
            declare
               Op    : constant Asis.Operator_Kinds := Resolve_Predefined_Op_Kind (N);
               Num_A : constant Natural := List_Length (NR.L1);
               R1, R2 : Univ_Real;
               I1, I2 : Big_Int;
            begin
               if Num_A = 1 then
                  if not Try_Fold_Univ_Real (Ctx, Get_Node (List_Item (NR.L1, 1)).C2, R1, Depth + 1) then
                     return False;
                  end if;
                  case Op is
                     when A_Unary_Plus_Operator | A_Plus_Operator =>
                        Val := R1;
                        return True;
                     when A_Unary_Minus_Operator | A_Minus_Operator =>
                        Val := -R1;
                        return True;
                     when An_Abs_Operator =>
                        Val := abs R1;
                        return True;
                     when others =>
                        return False;
                  end case;
               elsif Num_A = 2 then
                  declare
                     A1 : constant Node_Id := Get_Node (List_Item (NR.L1, 1)).C2;
                     A2 : constant Node_Id := Get_Node (List_Item (NR.L1, 2)).C2;
                  begin
                     case Op is
                        when A_Plus_Operator =>
                           if Try_Fold_Univ_Real (Ctx, A1, R1, Depth + 1)
                             and then Try_Fold_Univ_Real (Ctx, A2, R2, Depth + 1)
                           then
                              Val := R1 + R2;
                              return True;
                           end if;
                        when A_Minus_Operator =>
                           if Try_Fold_Univ_Real (Ctx, A1, R1, Depth + 1)
                             and then Try_Fold_Univ_Real (Ctx, A2, R2, Depth + 1)
                           then
                              Val := R1 - R2;
                              return True;
                           end if;
                        when A_Multiply_Operator =>
                           if Try_Fold_Univ_Real (Ctx, A1, R1, Depth + 1)
                             and then Try_Fold_Univ_Real (Ctx, A2, R2, Depth + 1)
                           then
                              Val := R1 * R2;
                              return True;
                           elsif Try_Fold_Univ_Real (Ctx, A1, R1, Depth + 1)
                             and then Try_Fold_Univ_Int (Ctx, A2, I2, Depth + 1)
                           then
                              Val := R1 * From_Big_Int (I2);
                              return True;
                           elsif Try_Fold_Univ_Int (Ctx, A1, I1, Depth + 1)
                             and then Try_Fold_Univ_Real (Ctx, A2, R2, Depth + 1)
                           then
                              Val := From_Big_Int (I1) * R2;
                              return True;
                           end if;
                        when A_Divide_Operator =>
                           if Try_Fold_Univ_Real (Ctx, A1, R1, Depth + 1)
                             and then Try_Fold_Univ_Real (Ctx, A2, R2, Depth + 1)
                             and then not Is_Zero (R2)
                           then
                              Val := R1 / R2;
                              return True;
                           elsif Try_Fold_Univ_Real (Ctx, A1, R1, Depth + 1)
                             and then Try_Fold_Univ_Int (Ctx, A2, I2, Depth + 1)
                             and then not Is_Zero (I2)
                           then
                              Val := R1 / From_Big_Int (I2);
                              return True;
                           end if;
                        when An_Exponentiate_Operator =>
                           if Try_Fold_Univ_Real (Ctx, A1, R1, Depth + 1)
                             and then Try_Fold_Univ_Int (Ctx, A2, I2, Depth + 1)
                             and then Fits_I64 (I2)
                           then
                              declare
                                 Exp : constant Integer_64 := To_I64 (I2);
                              begin
                                 if Exp >= -4096 and then Exp <= 4096
                                   and then (Exp >= 0 or else not Is_Zero (R1))
                                 then
                                    Val := R1 ** Integer (Exp);
                                    return True;
                                 end if;
                              end;
                           end if;
                        when others =>
                           null;
                     end case;
                  end;
               end if;
            end;
            return False;

         when others =>
            return False;
      end case;
   end Try_Fold_Univ_Real;

   -- RM 4.6(38): Populate bounds on an unconstrained array type conversion result
   -- and emit target index base-type and per-dimension non-null subtype checks.
   procedure Emit_Uncon_Array_Conv_Checks
     (Ctx   : in out Context;
      Res   : in out Expr_Val;
      Src_V : Expr_Val;
      Dst_T : Node_Id)
   is
      DTI : constant Type_Info := Get_Type_Info (Ctx, Dst_T);
   begin
      Res          := Src_V;
      Res.Kind     := EK_Slice;
      Res.Ada_Type := Dst_T;
      Res.Pir_Type := To_Unbounded_String ("ptr");
      Res.NDims    := DTI.NDims;
      for D in 1 .. DTI.NDims loop
         if Length (Res.First_Regs (D)) = 0 or else Length (Res.Last_Regs (D)) = 0 then
            A95_CG_Expr.Arrays.Get_Array_Dim_Bounds
              (Ctx, Src_V, D, Res.First_Regs (D), Res.Last_Regs (D));
         end if;
         if Ctx.Enable_Checks and then D <= Max_Array_Dims
           and then Node_Valid (DTI.Dims (D).Idx_Type)
           and then Length (Res.First_Regs (D)) > 0
           and then Length (Res.Last_Regs (D)) > 0
         then
            declare
               Idx_T : constant Node_Id   := DTI.Dims (D).Idx_Type;
               ITI   : constant Type_Info := Get_Type_Info (Ctx, Idx_T);
               FR    : constant String    := To_String (Res.First_Regs (D));
               LR    : constant String    := To_String (Res.Last_Regs (D));
            begin
               if ITI.Kind = TK_Scalar and then not ITI.Is_Float and then not ITI.Is_Fixed then
                  -- 1. Unconditional check against Idx_T'Base
                  if Is_Enumeration (Idx_T) then
                     declare
                        Root_E : constant Node_Id := Root_Type_Decl (Idx_T);
                        EDef   : constant Node_Id :=
                          (if Node_Valid (Root_E) then Get_Node (Root_E).C2 else Nil_Node_Id);
                        N_Lits : Natural := 0;
                     begin
                        if Node_Valid (EDef)
                          and then Get_Node (EDef).Def_Kind = A_Type_Definition
                          and then Get_Node (EDef).Type_Kind = An_Enumeration_Type_Definition
                        then
                           N_Lits := List_Length (Get_Node (EDef).L1);
                        end if;
                        if N_Lits > 0 then
                           declare
                              Hi_C : constant String := Emit_Int_Const (Ctx, Integer_64 (N_Lits - 1), "i64", "ebh");
                              FL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfl");
                              FH   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bfh");
                              LL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bll");
                              LH   : constant String := Pir_Emit.Next_Reg (Ctx.E, "blh");
                              B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bb1");
                              B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "bb2");
                              Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "bbad");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, FL & " = cmp_lt_s.i64 " & FR & ", 0");
                              Pir_Emit.Emit_Inst (Ctx.E, FH & " = cmp_gt_s.i64 " & FR & ", " & Hi_C);
                              Pir_Emit.Emit_Inst (Ctx.E, LL & " = cmp_lt_s.i64 " & LR & ", 0");
                              Pir_Emit.Emit_Inst (Ctx.E, LH & " = cmp_gt_s.i64 " & LR & ", " & Hi_C);
                              Pir_Emit.Emit_Inst (Ctx.E, B1 & " = or.i8 " & FL & ", " & FH);
                              Pir_Emit.Emit_Inst (Ctx.E, B2 & " = or.i8 " & LL & ", " & LH);
                              Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                              Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                           end;
                        end if;
                     end;
                  else
                     declare
                        Bits : constant Natural := Int_Bits_Of_Pir (To_String (ITI.Pir_Type));
                     begin
                        if ITI.Is_Unsigned then
                           declare
                              Max_U : constant Unsigned_64 :=
                                (if ITI.Is_Modular and then ITI.Modulus_U64 > 0
                                 then ITI.Modulus_U64 - 1
                                 else Unsigned_Max_For_Bits (Bits));
                              FL    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ufl");
                              LL    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ull");
                              Neg   : constant String := Pir_Emit.Next_Reg (Ctx.E, "uneg");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, FL & " = cmp_lt_s.i64 " & FR & ", 0");
                              Pir_Emit.Emit_Inst (Ctx.E, LL & " = cmp_lt_s.i64 " & LR & ", 0");
                              Pir_Emit.Emit_Inst (Ctx.E, Neg & " = or.i8 " & FL & ", " & LL);
                              Emit_Check_Fail_If (Ctx, Neg, Constraint_Error_Tag (Ctx));
                              if Max_U < Unsigned_64 (Integer_64'Last) then
                                 declare
                                    Hi_C : constant String := Emit_Int_Const (Ctx, Integer_64 (Max_U), "i64", "ubh");
                                    FH   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ufh");
                                    LH   : constant String := Pir_Emit.Next_Reg (Ctx.E, "ulh");
                                    Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "ubad");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, FH & " = cmp_gt_s.i64 " & FR & ", " & Hi_C);
                                    Pir_Emit.Emit_Inst (Ctx.E, LH & " = cmp_gt_s.i64 " & LR & ", " & Hi_C);
                                    Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & FH & ", " & LH);
                                    Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                                 end;
                              end if;
                           end;
                        elsif Bits < 64 then
                           declare
                              Lo_C : constant String := Emit_Int_Const (Ctx, Signed_Min_For_Bits (Bits), "i64", "sbl");
                              Hi_C : constant String := Emit_Int_Const (Ctx, Signed_Max_For_Bits (Bits), "i64", "sbh");
                              FL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfl");
                              FH   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sfh");
                              LL   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sll");
                              LH   : constant String := Pir_Emit.Next_Reg (Ctx.E, "slh");
                              B1   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sb1");
                              B2   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sb2");
                              Bad  : constant String := Pir_Emit.Next_Reg (Ctx.E, "sbad");
                           begin
                              Pir_Emit.Emit_Inst (Ctx.E, FL & " = cmp_lt_s.i64 " & FR & ", " & Lo_C);
                              Pir_Emit.Emit_Inst (Ctx.E, FH & " = cmp_gt_s.i64 " & FR & ", " & Hi_C);
                              Pir_Emit.Emit_Inst (Ctx.E, LL & " = cmp_lt_s.i64 " & LR & ", " & Lo_C);
                              Pir_Emit.Emit_Inst (Ctx.E, LH & " = cmp_gt_s.i64 " & LR & ", " & Hi_C);
                              Pir_Emit.Emit_Inst (Ctx.E, B1 & " = or.i8 " & FL & ", " & FH);
                              Pir_Emit.Emit_Inst (Ctx.E, B2 & " = or.i8 " & LL & ", " & LH);
                              Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                              Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                           end;
                        end if;
                     end;
                  end if;

                  -- 2. If non-null (First <= Last), check both bounds against target index subtype Idx_T
                  if not ITI.Has_Enum_Rep then
                     declare
                        Non_Null : constant String := Pir_Emit.Next_Reg (Ctx.E, "acnn");
                        Chk_L    : constant String := Pir_Emit.Next_Label (Ctx.E, "ac_chk");
                        Done_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ac_dn");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, Non_Null & " = cmp_le_s.i64 " & FR & ", " & LR);
                        Pir_Emit.Emit_Term (Ctx.E, "br " & Non_Null & ", " & Chk_L & ", " & Done_L);
                        Pir_Emit.Emit_Label (Ctx.E, Chk_L);
                        Emit_Range_Check (Ctx, FR, "i64", Idx_T);
                        Emit_Range_Check (Ctx, LR, "i64", Idx_T);
                        Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
                        Pir_Emit.Emit_Label (Ctx.E, Done_L);
                     end;
                  end if;
               end if;
            end;
         end if;
      end loop;
   end Emit_Uncon_Array_Conv_Checks;

   -- =========================================================================
   -- Main Expression & LValue Evaluators
   -- =========================================================================

   -- Return True if E is or contains an attribute that must be lowered through
   -- codegen rather than short-circuited via Sem's static value cache:
   --   * 'Size / 'Fore (computed with full layout/fixed-point range in Attrs)
   --   * Array or object 'First / 'Last / 'Length (not static in RM 4.9(7);
   --     avoids stale bounds on generic formal objects and slice renamings!)
   function Has_Unfoldable_Attr (E : Node_Id; Depth : Natural := 0) return Boolean is
      ER : Node_Rec;
   begin
      if not Node_Valid (E) or else Depth > 16 then
         return False;
      end if;
      ER := Get_Node (E);
      if ER.Elem_Kind /= An_Expression then
         return False;
      end if;
      case ER.Expr_Kind is
         when An_Attribute_Reference =>
            if ER.Attr_Kind in A_Size_Attribute | A_Fore_Attribute | A_Length_Attribute then
               return True;
            elsif ER.Attr_Kind in A_First_Attribute | A_Last_Attribute then
               declare
                  Pfx : constant Node_Id := ER.C1;
               begin
                  if not Node_Valid (Pfx) then
                     return True;
                  end if;
                  declare
                     PR   : constant Node_Rec := Get_Node (Pfx);
                     Def  : Node_Id := PR.Sem_Def;
                     Decl : Node_Id := Nil_Node_Id;
                  begin
                     if not Node_Valid (Def) and then PR.Expr_Kind = A_Selected_Component
                       and then Node_Valid (PR.C2)
                     then
                        Def := Get_Node (PR.C2).Sem_Def;
                     end if;
                     if Node_Valid (Def) then
                        Decl := Decl_Of_Def_Name (Def);
                     end if;
                     if Node_Valid (PR.Sem_Type) and then Is_Array (PR.Sem_Type) then
                        return True;
                     end if;
                     if Node_Valid (Decl)
                       and then Get_Node (Decl).Elem_Kind = A_Declaration
                       and then Get_Node (Decl).Decl_Kind in
                         A_Variable_Declaration
                         | A_Constant_Declaration
                         | A_Deferred_Constant_Declaration
                         | An_Object_Renaming_Declaration
                         | A_Parameter_Specification
                         | A_Formal_Object_Declaration
                     then
                        return True;
                     end if;
                  end;
               end;
            end if;
            return False;
         when A_Function_Call =>
            for I in 1 .. List_Length (ER.L1) loop
               declare
                  It  : constant Node_Id  := List_Item (ER.L1, I);
                  Arg : constant Node_Id  :=
                    (if Get_Node (It).Elem_Kind = An_Association and then Node_Valid (Get_Node (It).C2)
                     then Get_Node (It).C2 else It);
               begin
                  if Has_Unfoldable_Attr (Arg, Depth + 1) then
                     return True;
                  end if;
               end;
            end loop;
            return False;
         when A_Parenthesized_Expression =>
            return Has_Unfoldable_Attr (ER.C1, Depth + 1);
         when A_Type_Conversion | A_Qualified_Expression =>
            return Has_Unfoldable_Attr (ER.C2, Depth + 1);
         when An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit
            | An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test
         =>
            return Has_Unfoldable_Attr (ER.C1, Depth + 1)
              or else Has_Unfoldable_Attr (ER.C2, Depth + 1);
         when others =>
            return False;
      end case;
   end Has_Unfoldable_Attr;

   -- Return True if T denotes a synthetic anonymous access-to-object type
   -- (e.g., an access parameter or access discriminant type).
   function Is_Anon_Access_Type (Ctx : Context; T : Node_Id) return Boolean is
      B : constant Node_Id := Base_Type_Decl (T);
   begin
      if not Node_Valid (B) then
         return False;
      end if;
      if Ctx.Sem /= null and then Is_Universal_Access (Ctx.Sem.all, B) then
         return False;
      end if;
      return Is_Access_To_Object (B)
        and then Get_Node (B).Is_Part_Of_Implicit
        and then List_Length (Get_Node (B).L1) = 0;
   end Is_Anon_Access_Type;

   -- Return True if Decl_N is declared directly inside Ctx.Cur_Subp_Node (not in
   -- an enclosing or sibling master), so its dynamic accessibility level is always
   -- strictly deeper than any access parameter of Ctx.Cur_Subp_Node (RM 3.10.2(29)).
   function Is_Decl_Local_To_Cur_Subp (Ctx : Context; Decl_N : Node_Id) return Boolean is
      Walk : Node_Id := (if Node_Valid (Decl_N) then Get_Node (Decl_N).Parent else Nil_Node_Id);
   begin
      if not Node_Valid (Ctx.Cur_Subp_Node) then
         return False;
      end if;
      declare
         Cur_Body : constant Node_Id := Get_Node (Ctx.Cur_Subp_Node).Sem_Body;
      begin
         for Step in 1 .. 32 loop
            exit when not Node_Valid (Walk);
            if Walk = Ctx.Cur_Subp_Node
              or else (Node_Valid (Cur_Body) and then Walk = Cur_Body)
            then
               return True;
            end if;
            declare
               WR : constant Node_Rec := Get_Node (Walk);
            begin
               if WR.Elem_Kind = A_Declaration
                 and then WR.Decl_Kind in A_Procedure_Body_Declaration
                                        | A_Function_Body_Declaration
                                        | A_Task_Body_Declaration
                                        | A_Protected_Body_Declaration
               then
                  return False;
               end if;
               Walk := WR.Parent;
            end;
         end loop;
      end;
      return False;
   end Is_Decl_Local_To_Cur_Subp;

   -- Trace an expression (for X'Access or access conversion) to find if its dynamic
   -- accessibility level comes from an access parameter's Acc_Level_Reg.
   function Find_Access_Param_Level_Reg
     (Ctx          : in out Context;
      Expr_N       : Node_Id;
      Follow_Deref : Boolean;
      Reg          : out Unbounded_String) return Boolean
   is
      Cur : Node_Id := Expr_N;
   begin
      Reg := Null_Unbounded_String;
      for Ren_Step in 1 .. 8 loop
         while Node_Valid (Cur) and then Get_Node (Cur).Elem_Kind = An_Expression loop
            declare
               CR : constant Node_Rec := Get_Node (Cur);
            begin
               if CR.Expr_Kind = A_Parenthesized_Expression and then Node_Valid (CR.C1) then
                  Cur := CR.C1;
               elsif Follow_Deref and then CR.Expr_Kind = A_Type_Conversion and then Node_Valid (CR.C2) then
                  Cur := CR.C2;
               elsif Follow_Deref and then CR.Expr_Kind in An_Indexed_Component | A_Slice
                 and then Node_Valid (CR.C1)
               then
                  Cur := CR.C1;
               elsif Follow_Deref and then CR.Expr_Kind = A_Selected_Component
                 and then not Is_Package_Or_Expanded_Ref (Cur)
                 and then Node_Valid (CR.C1)
               then
                  Cur := CR.C1;
               elsif Follow_Deref and then CR.Expr_Kind = An_Explicit_Dereference
                 and then Node_Valid (CR.C1)
               then
                  Cur := CR.C1;
                  exit;
               else
                  exit;
               end if;
            end;
         end loop;

         if not Node_Valid (Cur) or else Get_Node (Cur).Elem_Kind /= An_Expression then
            return False;
         end if;

         declare
            CR    : constant Node_Rec := Get_Node (Cur);
            S_Def : Node_Id := Nil_Node_Id;
            Found : Boolean := False;
            SVI   : Var_Info;
         begin
            if CR.Expr_Kind = An_Identifier then
               S_Def := CR.Sem_Def;
            elsif CR.Expr_Kind = A_Selected_Component and then Is_Package_Or_Expanded_Ref (Cur) then
               S_Def := CR.Sem_Def;
               if not Node_Valid (S_Def) and then Node_Valid (CR.C2) then
                  S_Def := Get_Node (CR.C2).Sem_Def;
               end if;
            end if;
            if not Node_Valid (S_Def) then
               return False;
            end if;
            SVI := Lookup_Var (Ctx, S_Def, Found);
            if Found and then Length (SVI.Acc_Level_Reg) > 0 then
               Reg := SVI.Acc_Level_Reg;
               return True;
            end if;
            -- RM 3.10.2(13): Follow object renaming declarations (e.g., Ren : T renames X.all)
            declare
               Decl_N : constant Node_Id := Decl_Of_Def_Name (S_Def);
            begin
               if Follow_Deref and then Node_Valid (Decl_N)
                 and then Get_Node (Decl_N).Elem_Kind = A_Declaration
                 and then Get_Node (Decl_N).Decl_Kind = An_Object_Renaming_Declaration
                 and then Node_Valid (Get_Node (Decl_N).C2)
               then
                  Cur := Get_Node (Decl_N).C2;
               else
                  return False;
               end if;
            end;
         end;
      end loop;
      return False;
   end Find_Access_Param_Level_Reg;

   -- Return True if Expr_N selects an access discriminant (Obj.Disc, RM 3.10.2(12)),
   -- setting Container to Obj so its accessibility level is taken from Obj.
   function Is_Access_Discriminant_Selection
     (Expr_N    : Node_Id;
      Container : out Node_Id) return Boolean
   is
      Cur : Node_Id := Expr_N;
   begin
      Container := Nil_Node_Id;
      while Node_Valid (Cur)
        and then Get_Node (Cur).Elem_Kind = An_Expression
        and then Get_Node (Cur).Expr_Kind = A_Parenthesized_Expression
      loop
         Cur := Get_Node (Cur).C1;
      end loop;
      if not Node_Valid (Cur)
        or else Get_Node (Cur).Elem_Kind /= An_Expression
        or else Get_Node (Cur).Expr_Kind /= A_Selected_Component
        or else Is_Package_Or_Expanded_Ref (Cur)
      then
         return False;
      end if;
      declare
         CR    : constant Node_Rec := Get_Node (Cur);
         D_Def : Node_Id := Nil_Node_Id;
         D_Dcl : Node_Id := Nil_Node_Id;
      begin
         if Node_Valid (CR.C2) then
            D_Def := Get_Node (CR.C2).Sem_Def;
            D_Dcl := Get_Node (CR.C2).Sem_Decl;
         end if;
         if not Node_Valid (D_Dcl) and then Node_Valid (D_Def) then
            D_Dcl := Decl_Of_Def_Name (D_Def);
         end if;
         if Node_Valid (D_Dcl)
           and then Get_Node (D_Dcl).Elem_Kind = A_Declaration
           and then Get_Node (D_Dcl).Decl_Kind = A_Discriminant_Specification
           and then Get_Node (D_Dcl).Trait_Kind = An_Access_Definition_Trait
         then
            Container := CR.C1;
            return True;
         end if;
      end;
      return False;
   end Is_Access_Discriminant_Selection;

   -- Emit a runtime accessibility check (RM 3.10.2(29), RM 4.6(48), RM 12.3(11)):
   -- raises Program_Error if the source accessibility level is deeper than Tgt_T.
   procedure Emit_Access_Level_Check
     (Ctx            : in out Context;
      Tgt_T          : Node_Id;
      Src_Dyn_Reg    : String;
      Src_Static_Lvl : Natural)
   is
   begin
      if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E)
        or else not Node_Valid (Tgt_T) or else not Is_General_Access (Tgt_T)
        or else Is_Anon_Access_Type (Ctx, Tgt_T)
      then
         return;
      end if;
      if Ctx.Sem /= null and then Is_Universal_Access (Ctx.Sem.all, Tgt_T) then
         return;
      end if;

      declare
         Tgt_Base : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Tgt_T));
         Tgt_Lvl  : constant Natural := Accessibility_Level (Tgt_Base);
      begin
         if Src_Dyn_Reg'Length > 0 then
            if not Is_Decl_Local_To_Cur_Subp (Ctx, Tgt_Base) then
               declare
                  Tgt_C    : constant String := Emit_Int_Const (Ctx, Integer_64 (Tgt_Lvl), "i32", "tlvl");
                  Too_Deep : constant String := Pir_Emit.Next_Reg (Ctx.E, "adep");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Too_Deep & " = cmp_gt_s.i32 " & Src_Dyn_Reg & ", " & Tgt_C);
                  Emit_Check_Fail_If (Ctx, Too_Deep, Program_Error_Tag (Ctx));
               end;
            end if;
         elsif Src_Static_Lvl > Tgt_Lvl then
            declare
               Src_C    : constant String := Emit_Int_Const (Ctx, Integer_64 (Src_Static_Lvl), "i32", "slvl");
               Tgt_C    : constant String := Emit_Int_Const (Ctx, Integer_64 (Tgt_Lvl), "i32", "tlvl");
               Too_Deep : constant String := Pir_Emit.Next_Reg (Ctx.E, "adep");
            begin
               Pir_Emit.Emit_Inst (Ctx.E, Too_Deep & " = cmp_gt_s.i32 " & Src_C & ", " & Tgt_C);
               Emit_Check_Fail_If (Ctx, Too_Deep, Program_Error_Tag (Ctx));
            end;
         end if;
      end;
   end Emit_Access_Level_Check;

   -- Return the constrained record subtype (if any) designated by Acc_T, including
   -- `access all S'Class` where S is a constrained tagged subtype (RM 3.9(2)).
   function Constrained_Designated_Record_Subtype (Acc_T : Node_Id) return Node_Id is
      Des_T : constant Node_Id := Designated_Type (Acc_T);
   begin
      if Node_Valid (Des_T) and then not Is_Class_Wide (Des_T)
        and then Node_Valid (Find_Record_Disc_Constraint (Des_T))
      then
         return Des_T;
      end if;
      declare
         Acc_Decl : constant Node_Id := Full_Type_Decl (Base_Type_Decl (Acc_T));
      begin
         if Node_Valid (Acc_Decl)
           and then Get_Node (Acc_Decl).Elem_Kind = A_Declaration
           and then Get_Node (Acc_Decl).Decl_Kind = An_Ordinary_Type_Declaration
           and then Node_Valid (Get_Node (Acc_Decl).C2)
           and then Get_Node (Get_Node (Acc_Decl).C2).Type_Kind = An_Access_Type_Definition
           and then Node_Valid (Get_Node (Get_Node (Acc_Decl).C2).C1)
         then
            declare
               Des_Ind : constant Node_Id := Get_Node (Get_Node (Acc_Decl).C2).C1;
            begin
               if Get_Node (Des_Ind).Elem_Kind = A_Definition
                 and then Get_Node (Des_Ind).Def_Kind = A_Subtype_Indication
                 and then Node_Valid (Get_Node (Des_Ind).C1)
               then
                  declare
                     Mark : constant Node_Id := Get_Node (Des_Ind).C1;
                  begin
                     if Get_Node (Mark).Elem_Kind = An_Expression
                       and then Get_Node (Mark).Expr_Kind = An_Attribute_Reference
                       and then Get_Node (Mark).Attr_Kind = A_Class_Attribute
                       and then Node_Valid (Get_Node (Mark).C1)
                     then
                        declare
                           S : constant Node_Id := Resolve_Mark_Type (Get_Node (Mark).C1);
                        begin
                           if Node_Valid (S) and then Node_Valid (Find_Record_Disc_Constraint (S)) then
                              return S;
                           end if;
                        end;
                     elsif Node_Valid (Find_Record_Disc_Constraint (Des_Ind)) then
                        return Des_Ind;
                     end if;
                  end;
               end if;
            end;
         end if;
      end;
      return Nil_Node_Id;
   end Constrained_Designated_Record_Subtype;

   -- Emit a non-null discriminant check when an access value targets a constrained
   -- designated record subtype or constrained S'Class subtype (RM 3.9(2), 4.6(42)).
   procedure Emit_Access_Desig_Disc_Check
     (Ctx     : in out Context;
      Ptr_Reg : String;
      Dst_Acc : Node_Id)
   is
      Sub_T : constant Node_Id := Constrained_Designated_Record_Subtype (Dst_Acc);
   begin
      if not Ctx.Enable_Checks or else Pir_Emit.Is_Terminated (Ctx.E)
        or else not Node_Valid (Sub_T) or else Ptr_Reg'Length = 0
      then
         return;
      end if;
      declare
         Is_Null : constant String := Pir_Emit.Next_Reg (Ctx.E, "adn");
         Chk_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ad_ck");
         Done_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "ad_ok");
      begin
         Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & Ptr_Reg & ", null");
         Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Null & ", " & Done_L & ", " & Chk_L);
         Pir_Emit.Emit_Label (Ctx.E, Chk_L);
         Emit_Record_Disc_Check (Ctx, Ptr_Reg, Sub_T);
         if not Pir_Emit.Is_Terminated (Ctx.E) then
            Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
         end if;
         Pir_Emit.Emit_Label (Ctx.E, Done_L);
      end;
   end Emit_Access_Desig_Disc_Check;

   -- RM 3.5(40): T'Wide_Value takes a Wide_String (i16 elements); narrow Latin-1
   -- characters to an 8-bit buffer before calling the runtime numeric parsers.
   -- Works for both An_Attribute_Reference (with args in R.L1) and A_Function_Call
   -- (with attribute prefix in R.C1 and args in R.L1).
   function Try_Emit_Wide_Value_Attr
     (Ctx   : in out Context;
      Pfx_N : Node_Id;
      Args  : List_Slice;
      Res   : out Expr_Val) return Boolean
   is
   begin
      if List_Length (Args) < 1 or else not Node_Valid (Pfx_N) then
         return False;
      end if;
      declare
         DT     : constant Node_Id := Resolve_Mark_Type (Pfx_N);
         Base_T : constant Node_Id := (if Node_Valid (DT) then Base_Type_Decl (DT) else Nil_Node_Id);
         DTI    : constant Type_Info := Get_Type_Info (Ctx, Base_T);
      begin
         if not Node_Valid (Base_T)
           or else DTI.Kind /= TK_Scalar
           or else Is_Access (Base_T)
           or else Is_Enumeration (DT)
         then
            return False;
         end if;
         declare
            Arg_It : constant Node_Id := List_Item (Args, 1);
            Arg_E  : constant Node_Id :=
              (if Get_Node (Arg_It).Elem_Kind = An_Association and then Node_Valid (Get_Node (Arg_It).C2)
               then Get_Node (Arg_It).C2 else Arg_It);
            SV     : constant Expr_Val :=
              Emit_Expr
                (Ctx, Arg_E,
                 (if Ctx.Sem /= null then Ctx.Sem.Std.Wide_String_Decl else Nil_Node_Id));
            F64    : Unbounded_String;
            L64    : Unbounded_String;
            Len64  : Unbounded_String;
            Len32  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvl");
            PT     : constant String := To_String (DTI.Pir_Type);
            SP     : Unbounded_String;
            Comp_T : constant Node_Id :=
              (if Node_Valid (SV.Ada_Type) then Array_Component_Type (SV.Ada_Type) else Nil_Node_Id);
            Comp_S : constant Natural :=
              (if Node_Valid (Comp_T) then Get_Type_Info (Ctx, Comp_T).Byte_Size else 2);
         begin
            A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, SV, 1, F64, L64);
            Len64 := To_Unbounded_String
              (A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64)));
            Pir_Emit.Emit_Inst (Ctx.E, Len32 & " = trunc.i32 " & To_String (Len64));

            if Comp_S = 2 then
               declare
                  Alloc_S : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvsz");
                  NBuf    : Unbounded_String;
                  IV_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "wviv");
                  Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wv_h");
                  Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wv_b");
                  End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wv_e");
                  Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvi");
                  Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvc");
                  Src_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvsp");
                  WCh     : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvw");
                  Too_Big : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvb");
                  B8      : constant String := Pir_Emit.Next_Reg (Ctx.E, "wv8");
                  Dst_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvdp");
                  Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvn");
               begin
                  Pir_Emit.Emit_Inst (Ctx.E, Alloc_S & " = max_s.i64 " & To_String (Len64) & ", 1");
                  Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_S & ", 1", "ptr", NBuf, Nounwind => True);
                  Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca i64, align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                  Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                  Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Len64));
                  Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                  Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                  Pir_Emit.Emit_Inst (Ctx.E, Src_P & " = elem_ptr i16, " & To_String (SV.Reg) & ", " & Cur_I);
                  Pir_Emit.Emit_Inst (Ctx.E, WCh & " = load.i16 " & Src_P & ", align 2");
                  if Ctx.Enable_Checks then
                     Pir_Emit.Emit_Inst (Ctx.E, Too_Big & " = cmp_gt_u.i16 " & WCh & ", 255");
                     Emit_Check_Fail_If (Ctx, Too_Big, Constraint_Error_Tag (Ctx));
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, B8 & " = trunc.i8 " & WCh);
                  Pir_Emit.Emit_Inst (Ctx.E, Dst_P & " = ptr_add.i64 " & To_String (NBuf) & ", " & Cur_I);
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & B8 & ", " & Dst_P & ", align 1");
                  Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                  Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                  Pir_Emit.Emit_Label (Ctx.E, End_L);
                  SP := NBuf;
               end;
            else
               SP := SV.Reg;
            end if;

            Res.Kind     := EK_Scalar;
            Res.Ada_Type := Base_T;
            Res.Pir_Type := To_Unbounded_String (PT);
            Res.Align    := DTI.Align;
            if DTI.Is_Float then
               declare
                  RF : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_val_f64", To_String (SP) & ", " & Len32, "f64", RF);
                  if PT = "f32" then
                     declare
                        F32 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wft");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, F32 & " = fptrunc.f32 " & To_String (RF));
                        Res.Reg := To_Unbounded_String (F32);
                     end;
                  else
                     Res.Reg := RF;
                  end if;
               end;
            elsif DTI.Is_Fixed then
               declare
                  RF : Unbounded_String;
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_val_f64", To_String (SP) & ", " & Len32, "f64", RF);
                  Res.Reg := To_Unbounded_String
                    (Emit_Typed_Scalar_Convert
                       (Ctx, To_String (RF),
                        (if Ctx.Sem /= null then Ctx.Sem.Std.Long_Float_Decl else Nil_Node_Id),
                        "f64", Base_T, PT, Check_Range => True));
               end;
            else
               declare
                  RI   : Unbounded_String;
                  Bits : constant Natural := Int_Bits_Of_Pir (PT);
               begin
                  Emit_Call_Or_Invoke (Ctx, "@__ada_val_i64", To_String (SP) & ", " & Len32, "i64", RI);
                  if Ctx.Enable_Checks then
                     if DTI.Is_Unsigned then
                        declare
                           Max_U : constant Unsigned_64 :=
                             (if DTI.Is_Modular and then DTI.Modulus_U64 > 0
                              then DTI.Modulus_U64 - 1
                              else Unsigned_Max_For_Bits (Bits));
                           HiC   : constant String := Emit_U64_Const (Ctx, Max_U, "i64", "wvhi");
                           Neg   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvn");
                           Ovr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvo");
                           Bad   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvb");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Neg & " = cmp_lt_s.i64 " & To_String (RI) & ", 0");
                           Pir_Emit.Emit_Inst (Ctx.E, Ovr & " = cmp_gt_u.i64 " & To_String (RI) & ", " & HiC);
                           Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & Neg & ", " & Ovr);
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     elsif Bits < 64 then
                        declare
                           LoC : constant String := Emit_Int_Const (Ctx, Signed_Min_For_Bits (Bits), "i64", "wvlo");
                           HiC : constant String := Emit_Int_Const (Ctx, Signed_Max_For_Bits (Bits), "i64", "wvhi");
                           BL  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvl");
                           BH  : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvh");
                           Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "wvb");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, BL & " = cmp_lt_s.i64 " & To_String (RI) & ", " & LoC);
                           Pir_Emit.Emit_Inst (Ctx.E, BH & " = cmp_gt_s.i64 " & To_String (RI) & ", " & HiC);
                           Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & BL & ", " & BH);
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     end if;
                  end if;
                  Res.Reg := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (RI), "i64", PT, DTI.Is_Unsigned));
               end;
            end if;
            return True;
         end;
      end;
   end Try_Emit_Wide_Value_Attr;

   -- RM 3.5(28): T'Wide_Image returns Wide_String (i16 elements). Widen 8-bit
   -- String slices produced by Emit_Attribute to Wide_String.
   procedure Widen_String_Slice_To_Wide
     (Ctx : in out Context;
      Res : in out Expr_Val)
   is
   begin
      if Res.Kind /= EK_Slice
        or else Ctx.Sem = null
        or else not Node_Valid (Ctx.Sem.Std.Wide_String_Decl)
      then
         return;
      end if;
      declare
         Comp_T : constant Node_Id :=
           (if Node_Valid (Res.Ada_Type) then Array_Component_Type (Res.Ada_Type) else Nil_Node_Id);
         Comp_S : constant Natural :=
           (if Node_Valid (Comp_T) then Get_Type_Info (Ctx, Comp_T).Byte_Size else 1);
      begin
         if Comp_S = 1 then
            declare
               F64     : Unbounded_String;
               L64     : Unbounded_String;
               Len64   : Unbounded_String;
               Bytes64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "wib");
               Alloc_S : constant String := Pir_Emit.Next_Reg (Ctx.E, "wisz");
               WBuf    : Unbounded_String;
               IV_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "wiiv");
               Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wi_h");
               Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wi_b");
               End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "wi_e");
               Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wii");
               Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "wic");
               Src_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "wisp");
               B8      : constant String := Pir_Emit.Next_Reg (Ctx.E, "wi8");
               C16     : constant String := Pir_Emit.Next_Reg (Ctx.E, "wi16");
               Dst_P   : constant String := Pir_Emit.Next_Reg (Ctx.E, "widp");
               Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "win");
            begin
               A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Res, 1, F64, L64);
               Len64 := To_Unbounded_String
                 (A95_CG_Expr.Arrays.Emit_Dim_Len_I64 (Ctx, To_String (F64), To_String (L64)));
               Pir_Emit.Emit_Inst (Ctx.E, Bytes64 & " = shl.i64 " & To_String (Len64) & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, Alloc_S & " = max_s.i64 " & Bytes64 & ", 2");
               Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_S & ", 2", "ptr", WBuf, Nounwind => True);
               Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca i64, align 8");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
               Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
               Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
               Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Len64));
               Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
               Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
               Pir_Emit.Emit_Inst (Ctx.E, Src_P & " = ptr_add.i64 " & To_String (Res.Reg) & ", " & Cur_I);
               Pir_Emit.Emit_Inst (Ctx.E, B8 & " = load.i8 " & Src_P & ", align 1");
               Pir_Emit.Emit_Inst (Ctx.E, C16 & " = zext.i16 " & B8);
               Pir_Emit.Emit_Inst (Ctx.E, Dst_P & " = elem_ptr i16, " & To_String (WBuf) & ", " & Cur_I);
               Pir_Emit.Emit_Inst (Ctx.E, "store.i16 " & C16 & ", " & Dst_P & ", align 2");
               Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
               Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
               Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
               Pir_Emit.Emit_Label (Ctx.E, End_L);
               Res.Reg            := WBuf;
               Res.Ada_Type       := Ctx.Sem.Std.Wide_String_Decl;
               Res.Align          := 2;
               Res.NDims          := 1;
               Res.First_Regs (1) := F64;
               Res.Last_Regs (1)  := L64;
            end;
         end if;
      end;
   end Widen_String_Slice_To_Wide;

   function Emit_Expr
     (Ctx         : in out Context;
      Expr        : Node_Id;
      Target_Type : Node_Id := Nil_Node_Id) return Expr_Val
   is
      Res : Expr_Val;
      R   : Node_Rec;
   begin
      if not Node_Valid (Expr) then
         return Res;
      end if;
      R := Get_Node (Expr);

      -- Unified top-of-Emit_Expr static folding (RM 4.9(34-35))
      -- Handles exact unlimited-precision integer/modular/enum/float/fixed static
      -- expressions (e.g. -2_147_483_648, 2**100/2**99, 1**(10**10), 0*(10**300),
      -- obsolescent real attributes, etc.) without 64-bit intermediate overflow.
      if Ctx.Sem /= null
        and then R.Is_Static_Expr
        and then Has_Sem (Expr)
        and then not Has_Unfoldable_Attr (Expr)
      then
         declare
            SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Expr);
         begin
            if SI.Has_Static_Val
              and then SI.Static_Val.Kind in A95_Univ.SV_Int | A95_Univ.SV_Enum | A95_Univ.SV_Real
            then
               declare
                  ET : constant Node_Id :=
                    (if R.Expr_Kind in An_Integer_Literal | A_Real_Literal
                     then Pick_Type (Ctx, Target_Type, R.Sem_Type)
                     else Pick_Type (Ctx, R.Sem_Type, Target_Type));
                  ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               begin
                  if ETI.Kind = TK_Scalar and then To_String (ETI.Pir_Type) /= "ptr" then
                     if SI.Static_Val.Kind = A95_Univ.SV_Int
                       and then not ETI.Is_Float and then not ETI.Is_Fixed
                     then
                        declare
                           PT   : constant String :=
                             (if Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i64");
                           Bits : constant Natural := Int_Bits_Of_Pir (PT);
                           BI   : constant A95_Univ.Big_Int := SI.Static_Val.Int_Val;
                           Fits : Boolean := False;
                        begin
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := ET;
                           Res.Pir_Type := To_Unbounded_String (PT);
                           Res.Align    := Natural'Max (1, ETI.Align);
                           if ETI.Is_Unsigned then
                              if A95_Univ.Fits_U64 (BI)
                                and then A95_Univ.To_U64 (BI) <= Unsigned_Max_For_Bits (Bits)
                              then
                                 Fits    := True;
                                 Res.Reg := To_Unbounded_String (Emit_U64_Const (Ctx, A95_Univ.To_U64 (BI), PT, "su"));
                              end if;
                           else
                              if A95_Univ.Fits_I64 (BI)
                                and then A95_Univ.To_I64 (BI) >= Signed_Min_For_Bits (Bits)
                                and then A95_Univ.To_I64 (BI) <= Signed_Max_For_Bits (Bits)
                              then
                                 Fits    := True;
                                 Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (BI), PT, "si"));
                              end if;
                           end if;
                           if not Fits then
                              Emit_Raise_Tag (Ctx, Constraint_Error_Tag (Ctx));
                              Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "si"));
                           elsif Ctx.Enable_Checks
                             and then R.Expr_Kind in A_Type_Conversion | A_Qualified_Expression
                           then
                              Emit_Range_Check (Ctx, To_String (Res.Reg), PT, ET);
                           end if;
                           return Res;
                        end;
                     elsif SI.Static_Val.Kind = A95_Univ.SV_Enum
                       and then not ETI.Is_Float and then not ETI.Is_Fixed
                     then
                        declare
                           PT    : constant String :=
                             (if Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i8");
                           Rep_V : constant Integer_64 :=
                             Lookup_Enum_Rep_By_Pos (Ctx, ET, SI.Static_Val.Enum_Pos);
                        begin
                           Res.Kind     := EK_Scalar;
                           Res.Ada_Type := ET;
                           Res.Pir_Type := To_Unbounded_String (PT);
                           Res.Align    := Natural'Max (1, ETI.Align);
                           Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Rep_V, PT, "se"));
                           if Ctx.Enable_Checks
                             and then R.Expr_Kind in A_Type_Conversion | A_Qualified_Expression
                           then
                              Emit_Range_Check (Ctx, To_String (Res.Reg), PT, ET);
                           end if;
                           return Res;
                        end;
                     elsif SI.Static_Val.Kind = A95_Univ.SV_Real then
                        if ETI.Is_Fixed then
                           Res := Emit_Fixed_Real_Const (Ctx, SI.Static_Val.Real_Val, ET, ETI, "sfx");
                           if Ctx.Enable_Checks
                             and then not Pir_Emit.Is_Terminated (Ctx.E)
                             and then R.Expr_Kind in A_Type_Conversion | A_Qualified_Expression
                           then
                              Emit_Range_Check (Ctx, To_String (Res.Reg), To_String (Res.Pir_Type), ET);
                           end if;
                           return Res;
                        elsif ETI.Is_Float or else not Is_Concrete_Type (Ctx, ET) then
                           declare
                              FV : constant IEEE_Float_64 := A95_Univ.To_F64 (SI.Static_Val.Real_Val);
                              PT : constant String := (if ETI.Is_Float then To_String (ETI.Pir_Type) else "f64");
                           begin
                              -- RM A.5.3(51): Signed_Zeros = True; do not fold unary "-"(0.0)
                              -- through unsigned rational 0/1, which loses the IEEE -0.0 sign bit.
                              declare
                                 Is_Unary_Minus : constant Boolean :=
                                   R.Expr_Kind = A_Function_Call
                                   and then List_Length (R.L1) = 1
                                   and then Is_Predefined_Op_Call (Expr)
                                   and then Resolve_Predefined_Op_Kind (Expr) in A_Unary_Minus_Operator | A_Minus_Operator;
                              begin
                                 if FV /= 0.0 or else not Is_Unary_Minus then
                                    Res.Kind     := EK_Scalar;
                                    Res.Ada_Type := ET;
                                    Res.Pir_Type := To_Unbounded_String (PT);
                                    Res.Align    := (if PT = "f32" then 4 else 8);
                                    Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, FV, PT, "sf"));
                                    if Ctx.Enable_Checks
                                      and then R.Expr_Kind in A_Type_Conversion | A_Qualified_Expression
                                    then
                                       Emit_Range_Check (Ctx, To_String (Res.Reg), PT, ET);
                                    end if;
                                    return Res;
                                 end if;
                              end;
                           end;
                        end if;
                     end if;
                  end if;
               end;
            end if;
         end;
      end if;

      -- Fold pure universal-integer expressions & comparisons (e.g. -2_147_483_648,
      -- 2**100/2**99, 10**20 = 10**20 + 1) even when Sem did not pre-cache Static_Val.
      if R.Expr_Kind = A_Function_Call and then Is_Predefined_Op_Call (Expr) then
         declare
            use A95_Univ;
            Op    : constant Asis.Operator_Kinds := Resolve_Predefined_Op_Kind (Expr);
            Num_A : constant Natural := List_Length (R.L1);
         begin
            if Num_A = 2
              and then Op in An_Equal_Operator | A_Not_Equal_Operator
                           | A_Less_Than_Operator | A_Less_Than_Or_Equal_Operator
                           | A_Greater_Than_Operator | A_Greater_Than_Or_Equal_Operator
            then
               declare
                  A1 : constant Node_Id := Get_Node (List_Item (R.L1, 1)).C2;
                  A2 : constant Node_Id := Get_Node (List_Item (R.L1, 2)).C2;
                  V1 : Big_Int;
                  V2 : Big_Int;
                  R1 : Univ_Real;
                  R2 : Univ_Real;
               begin
                  if Try_Fold_Univ_Int (Ctx, A1, V1) and then Try_Fold_Univ_Int (Ctx, A2, V2) then
                     declare
                        Bool_T : constant Node_Id :=
                          (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
                        BVal   : constant Boolean :=
                          (case Op is
                              when An_Equal_Operator               => V1 = V2,
                              when A_Not_Equal_Operator            => V1 /= V2,
                              when A_Less_Than_Operator            => V1 < V2,
                              when A_Less_Than_Or_Equal_Operator   => V1 <= V2,
                              when A_Greater_Than_Operator         => V1 > V2,
                              when A_Greater_Than_Or_Equal_Operator => V1 >= V2,
                              when others                          => False);
                     begin
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := (if Node_Valid (R.Sem_Type) then R.Sem_Type else Bool_T);
                        Res.Pir_Type := To_Unbounded_String ("i8");
                        Res.Align    := 1;
                        Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, (if BVal then 1 else 0), "i8", "uc"));
                        return Res;
                     end;
                  elsif Try_Fold_Univ_Real (Ctx, A1, R1) and then Try_Fold_Univ_Real (Ctx, A2, R2) then
                     declare
                        Bool_T : constant Node_Id :=
                          (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
                        BVal   : constant Boolean :=
                          (case Op is
                              when An_Equal_Operator               => R1 = R2,
                              when A_Not_Equal_Operator            => R1 /= R2,
                              when A_Less_Than_Operator            => R1 < R2,
                              when A_Less_Than_Or_Equal_Operator   => R1 <= R2,
                              when A_Greater_Than_Operator         => R1 > R2,
                              when A_Greater_Than_Or_Equal_Operator => R1 >= R2,
                              when others                          => False);
                     begin
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := (if Node_Valid (R.Sem_Type) then R.Sem_Type else Bool_T);
                        Res.Pir_Type := To_Unbounded_String ("i8");
                        Res.Align    := 1;
                        Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, (if BVal then 1 else 0), "i8", "urc"));
                        return Res;
                     end;
                  end if;
               end;
            elsif (not Is_Concrete_Type (Ctx, R.Sem_Type))
              or else (Num_A = 1
                       and then Op in A_Unary_Minus_Operator | A_Unary_Plus_Operator | An_Abs_Operator)
            then
               declare
                  ET  : constant Node_Id := Pick_Type (Ctx, R.Sem_Type, Target_Type);
                  ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
                  BI  : Big_Int;
               begin
                  if ETI.Kind = TK_Scalar
                    and then not ETI.Is_Float
                    and then not ETI.Is_Fixed
                    and then not ETI.Is_Modular
                    and then To_String (ETI.Pir_Type) /= "ptr"
                    and then Try_Fold_Univ_Int (Ctx, Expr, BI)
                  then
                     declare
                        PT   : constant String :=
                          (if Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i64");
                        Bits : constant Natural := Int_Bits_Of_Pir (PT);
                     begin
                        if ETI.Is_Unsigned then
                           if Fits_U64 (BI) and then To_U64 (BI) <= Unsigned_Max_For_Bits (Bits) then
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := ET;
                              Res.Pir_Type := To_Unbounded_String (PT);
                              Res.Align    := Natural'Max (1, ETI.Align);
                              Res.Reg      := To_Unbounded_String (Emit_U64_Const (Ctx, To_U64 (BI), PT, "su"));
                              return Res;
                           end if;
                        else
                           if Fits_I64 (BI)
                             and then To_I64 (BI) >= Signed_Min_For_Bits (Bits)
                             and then To_I64 (BI) <= Signed_Max_For_Bits (Bits)
                           then
                              Res.Kind     := EK_Scalar;
                              Res.Ada_Type := ET;
                              Res.Pir_Type := To_Unbounded_String (PT);
                              Res.Align    := Natural'Max (1, ETI.Align);
                              Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, To_I64 (BI), PT, "si"));
                              return Res;
                           end if;
                        end if;
                     end;
                  end if;
               end;
            end if;
         end;
      end if;

      case R.Expr_Kind is
         when An_Integer_Literal =>
            declare
               ET  : constant Node_Id := Pick_Type (Ctx, Target_Type, R.Sem_Type);
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               PT  : constant String :=
                 (if ETI.Kind = TK_Scalar and then not ETI.Is_Float and then Length (ETI.Pir_Type) > 0
                  then To_String (ETI.Pir_Type)
                  else "i64");
               BI  : A95_Univ.Big_Int;
               Ok  : Boolean := False;
            begin
               if Ctx.Sem /= null and then Has_Sem (Expr) then
                  declare
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Expr);
                  begin
                     if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Int then
                        BI := SI.Static_Val.Int_Val;
                        Ok := True;
                     end if;
                  end;
               end if;
               if not Ok then
                  A95_Univ.Parse_Ada_Int (Name_Text (R.Name), BI, Ok);
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := ET;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := Natural'Max (1, ETI.Align);
               if ETI.Is_Unsigned and then A95_Univ.Fits_U64 (BI) then
                  Res.Reg := To_Unbounded_String (Emit_U64_Const (Ctx, A95_Univ.To_U64 (BI), PT, "u"));
               elsif A95_Univ.Fits_I64 (BI) then
                  Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, A95_Univ.To_I64 (BI), PT, "c"));
               else
                  Res.Reg := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "c"));
               end if;
               return Res;
            end;

         when A_Real_Literal =>
            declare
               ET  : constant Node_Id := Pick_Type (Ctx, Target_Type, R.Sem_Type);
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               UR  : A95_Univ.Univ_Real;
               Ok  : Boolean := False;
               FV  : IEEE_Float_64 := 0.0;
            begin
               if Ctx.Sem /= null and then Has_Sem (Expr) then
                  declare
                     SI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, Expr);
                  begin
                     if SI.Has_Static_Val and then SI.Static_Val.Kind = A95_Univ.SV_Real then
                        UR := SI.Static_Val.Real_Val;
                        Ok := True;
                     end if;
                  end;
               end if;
               if not Ok then
                  A95_Univ.Parse_Ada_Real (Name_Text (R.Name), UR, Ok);
               end if;
               if Ok then
                  FV := A95_Univ.To_F64 (UR);
               end if;

               if ETI.Is_Fixed then
                  if Ok then
                     return Emit_Fixed_Real_Const (Ctx, UR, ET, ETI, "fx");
                  else
                     declare
                        PT : constant String := To_String (ETI.Pir_Type);
                     begin
                        Res.Kind     := EK_Scalar;
                        Res.Ada_Type := ET;
                        Res.Pir_Type := To_Unbounded_String (PT);
                        Res.Align    := ETI.Align;
                        Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, 0, PT, "fx"));
                        return Res;
                     end;
                  end if;
               else
                  declare
                     PT : constant String := (if ETI.Is_Float then To_String (ETI.Pir_Type) else "f64");
                  begin
                     Res.Kind     := EK_Scalar;
                     Res.Ada_Type := ET;
                     Res.Pir_Type := To_Unbounded_String (PT);
                     Res.Align    := (if PT = "f32" then 4 else 8);
                     Res.Reg      := To_Unbounded_String (Emit_Float_Const (Ctx, FV, PT, "fc"));
                     return Res;
                  end;
               end if;
            end;

         when A_String_Literal =>
            return A95_CG_Expr.Arrays.Emit_String_Literal (Ctx, Expr, Pick_Type (Ctx, R.Sem_Type, Target_Type));

         when A_Character_Literal =>
            declare
               ET  : constant Node_Id := Pick_Type (Ctx, R.Sem_Type, Target_Type);
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
               PT  : constant String := (if ETI.Kind = TK_Scalar and then Length (ETI.Pir_Type) > 0 then To_String (ETI.Pir_Type) else "i8");
               Val : Integer_64 := 0;
            begin
               if Node_Valid (R.Sem_Def) then
                  Val := Lookup_Enum_Rep_For_Type (Ctx, ET, R.Sem_Def);
               else
                  declare
                     S : constant String := Name_Text (R.Name);
                  begin
                     if S'Length = 3 and then S (S'First) = ''' and then S (S'Last) = ''' then
                        Val := Integer_64 (Character'Pos (S (S'First + 1)));
                     end if;
                  end;
               end if;
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := ET;
               Res.Pir_Type := To_Unbounded_String (PT);
               Res.Align    := Natural'Max (1, ETI.Align);
               Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, Val, PT, "ch"));
               return Res;
            end;

         when An_Enumeration_Literal =>
            return Emit_Ident_Or_Ref (Ctx, Expr, R.Sem_Def, As_LValue => False, Target_Type => Target_Type);

         when A_Null_Literal =>
            declare
               ET  : constant Node_Id := Pick_Type (Ctx, Target_Type, R.Sem_Type);
               ETI : constant Type_Info := Get_Type_Info (Ctx, ET);
            begin
               if ETI.Kind = TK_Fat_Subp then
                  declare
                     Alloca_R : constant String := Pir_Emit.Next_Reg (Ctx.E, "nf");
                     P0       : constant String := Pir_Emit.Next_Reg (Ctx.E, "nf0");
                     P1       : constant String := Pir_Emit.Next_Reg (Ctx.E, "nf1");
                  begin
                     Pir_Emit.Emit_Entry_Alloca (Ctx.E, Alloca_R & " = alloca @AdaFatSubp, align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, P0 & " = field_ptr @AdaFatSubp, " & Alloca_R & ", 0");
                     Pir_Emit.Emit_Inst (Ctx.E, P1 & " = field_ptr @AdaFatSubp, " & Alloca_R & ", 1");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, " & P0 & ", align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, "store.ptr null, " & P1 & ", align 8");
                     Res.Kind     := EK_Fat_Subp;
                     Res.Reg      := To_Unbounded_String (Alloca_R);
                     Res.Ada_Type := ET;
                     Res.Pir_Type := To_Unbounded_String ("@AdaFatSubp");
                     Res.Align    := 8;
                     return Res;
                  end;
               else
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := ET;
                  Res.Pir_Type := To_Unbounded_String ("ptr");
                  Res.Align    := 8;
                  Res.Reg      := To_Unbounded_String (Emit_Int_Const (Ctx, 0, "ptr", "null"));
                  return Res;
               end if;
            end;

         when An_Identifier =>
            return Emit_Ident_Or_Ref (Ctx, Expr, R.Sem_Def, As_LValue => False, Target_Type => Target_Type);

         when A_Selected_Component =>
            if Is_Package_Or_Expanded_Ref (Expr) then
               declare
                  Def : Node_Id := R.Sem_Def;
               begin
                  if not Node_Valid (Def) and then Node_Valid (R.C2) then
                     Def := Get_Node (R.C2).Sem_Def;
                  end if;
                  return Emit_Ident_Or_Ref (Ctx, Expr, Def, As_LValue => False, Target_Type => Target_Type);
               end;
            else
               return A95_CG_Expr.Composite.Emit_Selected_Component (Ctx, Expr, As_LValue => False);
            end if;

         when An_Explicit_Dereference =>
            -- RM 4.1(8): Dereference of an access-to-parameterless-function (including
            -- `access protected function return T`) invokes the function with a null check!
            if Node_Valid (R.C1) and then Node_Valid (Get_Node (R.C1).Sem_Type)
              and then Get_Type_Info (Ctx, Get_Node (R.C1).Sem_Type).Kind = TK_Fat_Subp
              and then (not Node_Valid (R.Sem_Type)
                        or else Get_Type_Info (Ctx, R.Sem_Type).Kind /= TK_Fat_Subp)
            then
               declare
                  Syn_Call : constant Node_Id := New_Node (R.Unit, An_Expression);
                  CR       : Node_Rec := Get_Node (Syn_Call);
               begin
                  CR.Expr_Kind := A_Function_Call;
                  CR.C1        := Expr;
                  CR.Sem_Type  := R.Sem_Type;
                  Set_Node (Syn_Call, CR);
                  return A95_CG_Expr.Call.Emit_Subp_Call (Ctx, Syn_Call, Is_Func => True);
               end;
            end if;
            declare
               PV    : constant Expr_Val := Emit_Expr (Ctx, R.C1);
               Des_T : constant Node_Id :=
                 (if Node_Valid (R.Sem_Type) then R.Sem_Type else Designated_Type (PV.Ada_Type));
               DTI   : constant Type_Info := Get_Type_Info (Ctx, Des_T);
            begin
               Emit_Null_Check (Ctx, To_String (PV.Reg));
               if DTI.Kind = TK_Unconstrained_Array
                 or else (DTI.Kind = TK_Constrained_Array and then DTI.Is_Dynamic)
               then
                  A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, To_String (PV.Reg), Des_T, Res);
                  return Res;
               elsif DTI.Kind = TK_Scalar or else DTI.Kind = TK_Task then
                  declare
                     PT : constant String := (if DTI.Kind = TK_Task then "ptr" else To_String (DTI.Pir_Type));
                     LV : constant String := Pir_Emit.Next_Reg (Ctx.E, "dr");
                  begin
                     Pir_Emit.Emit_Inst
                       (Ctx.E, LV & " = load." & PT & " " & To_String (PV.Reg)
                        & ", align " & Pir_Emit.Img (Natural'Max (1, DTI.Align)));
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (LV);
                     Res.Ada_Type := Des_T;
                     Res.Pir_Type := To_Unbounded_String (PT);
                     Res.Align    := DTI.Align;
                     return Res;
                  end;
               elsif DTI.Kind = TK_Fat_Subp then
                  Res.Kind     := EK_Fat_Subp;
                  Res.Reg      := PV.Reg;
                  Res.Ada_Type := Des_T;
                  Res.Pir_Type := To_Unbounded_String ("@AdaFatSubp");
                  Res.Align    := 8;
                  return Res;
               else
                  Res.Kind     := EK_Addr;
                  Res.Reg      := PV.Reg;
                  Res.Ada_Type := Des_T;
                  Res.Pir_Type := DTI.Pir_Type;
                  Res.Align    := Elem_Storage_Align (DTI);
                  return Res;
               end if;
            end;

         when An_Indexed_Component =>
            return A95_CG_Expr.Arrays.Emit_Indexed_Component (Ctx, Expr, As_LValue => False);

         when A_Slice =>
            return A95_CG_Expr.Arrays.Emit_Slice (Ctx, Expr);

         when An_Attribute_Reference =>
            if R.Attr_Kind = A_Wide_Value_Attribute
              and then Try_Emit_Wide_Value_Attr (Ctx, R.C1, R.L1, Res)
            then
               return Res;
            end if;

            Res := A95_CG_Expr.Attrs.Emit_Attribute (Ctx, Expr, Target_Type);

            if R.Attr_Kind = A_Wide_Image_Attribute then
               Widen_String_Slice_To_Wide (Ctx, Res);
            end if;

            -- RM 3.9(2): Constrained designated subtype check for X'Access
            -- (accessibility checks for 'Access are owned solely by A95_CG_Expr.Attrs).
            if R.Attr_Kind = An_Access_Attribute
              and then Ctx.Enable_Checks
              and then Res.Kind = EK_Scalar
            then
               declare
                  Dst_T : constant Node_Id := Pick_Type (Ctx, Res.Ada_Type, Target_Type);
               begin
                  if Node_Valid (Dst_T) and then Is_Access_To_Object (Dst_T) then
                     Emit_Access_Desig_Disc_Check (Ctx, To_String (Res.Reg), Dst_T);
                  end if;
               end;
            end if;
            return Res;

         when A_Record_Aggregate =>
            return A95_CG_Expr.Composite.Emit_Record_Aggregate (Ctx, Expr, Pick_Type (Ctx, R.Sem_Type, Target_Type));

         when An_Extension_Aggregate =>
            return A95_CG_Expr.Composite.Emit_Extension_Aggregate (Ctx, Expr, Pick_Type (Ctx, R.Sem_Type, Target_Type));

         when A_Positional_Array_Aggregate | A_Named_Array_Aggregate =>
            return A95_CG_Expr.Arrays.Emit_Array_Aggregate (Ctx, Expr, Target_Type);

         when An_Allocation_From_Subtype | An_Allocation_From_Qualified_Expression =>
            return A95_CG_Expr.Composite.Emit_Allocator (Ctx, Expr, Pick_Type (Ctx, R.Sem_Type, Target_Type));

         when A_Parenthesized_Expression =>
            return Emit_Expr (Ctx, R.C1, Pick_Type (Ctx, Target_Type, R.Sem_Type));

         when An_And_Then_Short_Circuit | An_Or_Else_Short_Circuit =>
            declare
               Is_And    : constant Boolean := (R.Expr_Kind = An_And_Then_Short_Circuit);
               Bool_T    : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
               LV        : constant Expr_Val := Emit_Expr (Ctx, R.C1, Bool_T);
               RHS_Lbl   : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_rhs");
               Merge_Lbl : constant String := Pir_Emit.Next_Label (Ctx.E, "sc_end");
               Res_Reg   : constant String := Pir_Emit.Next_Reg (Ctx.E, "sc");
               RV        : Expr_Val;
            begin
               if Is_And then
                  Pir_Emit.Emit_Term (Ctx.E, "br " & To_String (LV.Reg) & ", " & RHS_Lbl & ", " & Merge_Lbl & "(0)");
               else
                  Pir_Emit.Emit_Term (Ctx.E, "br " & To_String (LV.Reg) & ", " & Merge_Lbl & "(1), " & RHS_Lbl);
               end if;
               Pir_Emit.Emit_Label (Ctx.E, RHS_Lbl);
               RV := Emit_Expr (Ctx, R.C2, Bool_T);
               if not Pir_Emit.Is_Terminated (Ctx.E) then
                  Pir_Emit.Emit_Term (Ctx.E, "jmp " & Merge_Lbl & "(" & To_String (RV.Reg) & ")");
               end if;
               Pir_Emit.Emit_Label (Ctx.E, Merge_Lbl, Res_Reg & ": i8");
               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Bool_T;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Align    := 1;
               Res.Reg      := To_Unbounded_String (Res_Reg);
               return Res;
            end;

         when An_In_Range_Membership_Test | A_Not_In_Range_Membership_Test =>
            declare
               Is_Not : constant Boolean := (R.Expr_Kind = A_Not_In_Range_Membership_Test);
               Bool_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
               XV     : constant Expr_Val := Emit_Expr (Ctx, R.C1);
               RTy    : Unbounded_String;
               Lo     : Unbounded_String;
               Hi     : Unbounded_String;
               XTI    : constant Type_Info := Get_Type_Info (Ctx, XV.Ada_Type);
            begin
               Emit_Discrete_Range (Ctx, R.C2, RTy, Lo, Hi);
               declare
                  C1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mlo");
                  C2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "mhi");
                  InR : constant String := Pir_Emit.Next_Reg (Ctx.E, "min");
               begin
                  if XTI.Is_Float then
                     declare
                        PT : constant String := To_String (RTy);
                        XR : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (XV.Reg), XV.Ada_Type, To_String (XV.Pir_Type), Nil_Node_Id, PT, False);
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PT & " " & XR & ", " & To_String (Lo));
                        Pir_Emit.Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PT & " " & XR & ", " & To_String (Hi));
                     end;
                  else
                     declare
                        W1  : constant Natural := Int_Bits_Of_Pir (To_String (XV.Pir_Type));
                        W2  : constant Natural := Int_Bits_Of_Pir (To_String (RTy));
                        CTy : constant String := (if W1 >= W2 then To_String (XV.Pir_Type) else To_String (RTy));
                        XR  : constant String := Emit_Int_Convert (Ctx, To_String (XV.Reg), To_String (XV.Pir_Type), CTy, XTI.Is_Unsigned);
                        LR  : constant String := Emit_Int_Convert (Ctx, To_String (Lo), To_String (RTy), CTy, XTI.Is_Unsigned);
                        HR  : constant String := Emit_Int_Convert (Ctx, To_String (Hi), To_String (RTy), CTy, XTI.Is_Unsigned);
                        Sfx : constant String := (if XTI.Is_Unsigned then "_u." else "_s.");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_ge" & Sfx & CTy & " " & XR & ", " & LR);
                        Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_le" & Sfx & CTy & " " & XR & ", " & HR);
                     end;
                  end if;
                  Pir_Emit.Emit_Inst (Ctx.E, InR & " = and.i8 " & C1 & ", " & C2);
                  Res.Kind     := EK_Scalar;
                  Res.Ada_Type := Bool_T;
                  Res.Pir_Type := To_Unbounded_String ("i8");
                  Res.Align    := 1;
                  if Is_Not then
                     declare
                        NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "mno");
                     begin
                        Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & InR & ", 1");
                        Res.Reg := To_Unbounded_String (NR);
                     end;
                  else
                     Res.Reg := To_Unbounded_String (InR);
                  end if;
                  return Res;
               end;
            end;

         when An_In_Type_Membership_Test | A_Not_In_Type_Membership_Test =>
            declare
               Is_Not : constant Boolean := (R.Expr_Kind = A_Not_In_Type_Membership_Test);
               Bool_T : constant Node_Id := (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
               MT     : constant Node_Id := Resolve_Mark_Type (R.C2);
               MTI    : constant Type_Info := Get_Type_Info (Ctx, MT);
               InR    : Unbounded_String;
            begin
               if Is_Class_Wide (MT) then
                  declare
                     XV : constant Expr_Val := Emit_Expr (Ctx, R.C1);
                  begin
                     InR := To_Unbounded_String (Emit_Tag_Membership (Ctx, To_String (XV.Reg), MT));
                  end;
               elsif MTI.Is_Tagged then
                  declare
                     XV      : constant Expr_Val := Emit_Expr (Ctx, R.C1);
                     Obj_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "otag");
                     T_Sym   : constant String := Ensure_Tag_Descriptor (Ctx, MT);
                     Tgt_Tag : constant String := Pir_Emit.Next_Reg (Ctx.E, "ttag");
                     Eq      : constant String := Pir_Emit.Next_Reg (Ctx.E, "teq");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, Obj_Tag & " = load.ptr " & To_String (XV.Reg) & ", align 8");
                     Pir_Emit.Emit_Inst (Ctx.E, Tgt_Tag & " = addr " & T_Sym);
                     Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq.ptr " & Obj_Tag & ", " & Tgt_Tag);
                     InR := To_Unbounded_String (Eq);
                  end;
               elsif MTI.Kind = TK_Scalar and then To_String (MTI.Pir_Type) /= "ptr" then
                  declare
                     XV  : constant Expr_Val := Emit_Expr (Ctx, R.C1);
                     BTy : Unbounded_String;
                     Lo  : Unbounded_String;
                     Hi  : Unbounded_String;
                     C1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tlo");
                     C2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "thi");
                     Ok  : constant String := Pir_Emit.Next_Reg (Ctx.E, "tin");
                  begin
                     Emit_Type_Bounds (Ctx, MT, BTy, Lo, Hi);
                     if Length (Lo) = 0 or else Length (Hi) = 0 then
                        InR := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "t1"));
                     elsif MTI.Is_Float then
                        declare
                           PT : constant String := To_String (BTy);
                           XR : constant String := Emit_Typed_Scalar_Convert (Ctx, To_String (XV.Reg), XV.Ada_Type, To_String (XV.Pir_Type), MT, PT, False);
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, C1 & " = fcmp_oge." & PT & " " & XR & ", " & To_String (Lo));
                           Pir_Emit.Emit_Inst (Ctx.E, C2 & " = fcmp_ole." & PT & " " & XR & ", " & To_String (Hi));
                           Pir_Emit.Emit_Inst (Ctx.E, Ok & " = and.i8 " & C1 & ", " & C2);
                           InR := To_Unbounded_String (Ok);
                        end;
                     elsif MTI.Is_Fixed
                       and then (To_String (XV.Pir_Type) = "f32" or else To_String (XV.Pir_Type) = "f64")
                     then
                        -- RM 4.5.2(27): Universal real / float tested against fixed-point subtype:
                        -- compare in f64 without overflowing i64 scaling!
                        declare
                           XF  : Unbounded_String := XV.Reg;
                           L64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Lo), To_String (BTy), False);
                           H64 : constant String := Emit_Widen_To_I64 (Ctx, To_String (Hi), To_String (BTy), False);
                           LF0 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fl0");
                           HF0 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fh0");
                           Sm  : constant String := Emit_Float_Const (Ctx, Get_Fixed_Small_F64 (Ctx, MT), "f64", "fsm");
                           LF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "flo");
                           HF  : constant String := Pir_Emit.Next_Reg (Ctx.E, "fhi");
                        begin
                           if To_String (XV.Pir_Type) = "f32" then
                              declare
                                 E64 : constant String := Pir_Emit.Next_Reg (Ctx.E, "fxe");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, E64 & " = fpext.f64 " & To_String (XV.Reg));
                                 XF := To_Unbounded_String (E64);
                              end;
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, LF0 & " = sitofp.f64 " & L64);
                           Pir_Emit.Emit_Inst (Ctx.E, HF0 & " = sitofp.f64 " & H64);
                           Pir_Emit.Emit_Inst (Ctx.E, LF  & " = fmul.f64 " & LF0 & ", " & Sm);
                           Pir_Emit.Emit_Inst (Ctx.E, HF  & " = fmul.f64 " & HF0 & ", " & Sm);
                           Pir_Emit.Emit_Inst (Ctx.E, C1  & " = fcmp_oge.f64 " & To_String (XF) & ", " & LF);
                           Pir_Emit.Emit_Inst (Ctx.E, C2  & " = fcmp_ole.f64 " & To_String (XF) & ", " & HF);
                           Pir_Emit.Emit_Inst (Ctx.E, Ok  & " = and.i8 " & C1 & ", " & C2);
                           InR := To_Unbounded_String (Ok);
                        end;
                     else
                        declare
                           W1  : constant Natural := Int_Bits_Of_Pir (To_String (XV.Pir_Type));
                           W2  : constant Natural := Int_Bits_Of_Pir (To_String (BTy));
                           CTy : constant String := (if W1 >= W2 then To_String (XV.Pir_Type) else To_String (BTy));
                           XTI : constant Type_Info := Get_Type_Info (Ctx, XV.Ada_Type);
                           XR  : constant String := Emit_Int_Convert (Ctx, To_String (XV.Reg), To_String (XV.Pir_Type), CTy, XTI.Is_Unsigned);
                           LR  : constant String := Emit_Int_Convert (Ctx, To_String (Lo), To_String (BTy), CTy, MTI.Is_Unsigned);
                           HR  : constant String := Emit_Int_Convert (Ctx, To_String (Hi), To_String (BTy), CTy, MTI.Is_Unsigned);
                           Sfx : constant String := (if MTI.Is_Unsigned then "_u." else "_s.");
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, C1 & " = cmp_ge" & Sfx & CTy & " " & XR & ", " & LR);
                           Pir_Emit.Emit_Inst (Ctx.E, C2 & " = cmp_le" & Sfx & CTy & " " & XR & ", " & HR);
                           Pir_Emit.Emit_Inst (Ctx.E, Ok & " = and.i8 " & C1 & ", " & C2);
                           InR := To_Unbounded_String (Ok);
                        end;
                     end if;
                  end;
               elsif MTI.Kind = TK_Constrained_Array then
                  declare
                     XV    : constant Expr_Val := Emit_Expr (Ctx, R.C1);
                     Tgt_A : Expr_Val;
                     Acc   : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "ain"));
                  begin
                     Tgt_A.Kind     := EK_Addr;
                     Tgt_A.Ada_Type := MT;
                     Tgt_A.NDims    := MTI.NDims;
                     for D in 1 .. MTI.NDims loop
                        declare
                           XF, XL, TF, TL : Unbounded_String;
                           E1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "af");
                           E2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "al");
                           E12 : constant String := Pir_Emit.Next_Reg (Ctx.E, "ab");
                           Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "an");
                        begin
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, XV, D, XF, XL);
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Tgt_A, D, TF, TL);
                           Pir_Emit.Emit_Inst (Ctx.E, E1  & " = cmp_eq.i64 " & To_String (XF) & ", " & To_String (TF));
                           Pir_Emit.Emit_Inst (Ctx.E, E2  & " = cmp_eq.i64 " & To_String (XL) & ", " & To_String (TL));
                           Pir_Emit.Emit_Inst (Ctx.E, E12 & " = and.i8 " & E1 & ", " & E2);
                           Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = and.i8 " & To_String (Acc) & ", " & E12);
                           Acc := To_Unbounded_String (Nxt);
                        end;
                     end loop;
                     InR := Acc;
                  end;
               elsif MTI.Kind = TK_Record then
                  declare
                     XV     : constant Expr_Val := Emit_Expr (Ctx, R.C1);
                     Acc    : Unbounded_String := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "rin"));
                     Constr : constant Node_Id := Find_Record_Disc_Constraint (MT);
                  begin
                     if Node_Valid (Constr) then
                        declare
                           Assocs   : constant List_Slice := Get_Node (Constr).L1;
                           Full_Rec : constant Node_Id := Full_Type_Decl (MT);
                           Probe_R  : Node_Id := Full_Rec;
                           Discs    : Node_Vecs.Vector;
                           Disc_Tys : Node_Vecs.Vector;

                           function Low_Str (S : String) return String is
                              Res_S : String := S;
                           begin
                              for K in Res_S'Range loop
                                 if Res_S (K) in 'A' .. 'Z' then
                                    Res_S (K) := Character'Val (Character'Pos (Res_S (K)) + 32);
                                 end if;
                              end loop;
                              return Res_S;
                           end Low_Str;
                        begin
                           -- Walk derivation chain if derived record inherits discriminants from parent
                           for Step in 1 .. 16 loop
                              exit when not Node_Valid (Probe_R);
                              declare
                                 Rec_R : constant Node_Rec := Get_Node (Probe_R);
                              begin
                                 if Node_Valid (Rec_R.C1)
                                   and then Get_Node (Rec_R.C1).Def_Kind = A_Known_Discriminant_Part
                                 then
                                    declare
                                       DL : constant List_Slice := Get_Node (Rec_R.C1).L1;
                                    begin
                                       for I in 1 .. List_Length (DL) loop
                                          declare
                                             DS  : constant Node_Id := List_Item (DL, I);
                                             DSR : constant Node_Rec := Get_Node (DS);
                                             DT  : constant Node_Id := Resolve_Mark_Type (DSR.C1);
                                          begin
                                             for J in 1 .. List_Length (DSR.L1) loop
                                                Discs.Append (List_Item (DSR.L1, J));
                                                Disc_Tys.Append (DT);
                                             end loop;
                                          end;
                                       end loop;
                                    end;
                                    exit;
                                 elsif Node_Valid (Rec_R.C2)
                                   and then Get_Node (Rec_R.C2).Def_Kind = A_Type_Definition
                                   and then Get_Node (Rec_R.C2).Type_Kind in
                                     A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                                   and then Node_Valid (Get_Node (Rec_R.C2).C1)
                                 then
                                    declare
                                       Nxt : constant Node_Id := Full_Type_Decl (Resolve_Mark_Type (Get_Node (Rec_R.C2).C1));
                                    begin
                                       exit when not Node_Valid (Nxt) or else Nxt = Probe_R;
                                       Probe_R := Nxt;
                                    end;
                                 else
                                    exit;
                                 end if;
                              end;
                           end loop;

                           for A_Idx in 1 .. List_Length (Assocs) loop
                              declare
                                 Assoc : constant Node_Id := List_Item (Assocs, A_Idx);
                                 AR    : constant Node_Rec := Get_Node (Assoc);
                                 Sels  : constant List_Slice := AR.L1;

                                 procedure Check_Disc_At (D_Pos : Positive) is
                                    D_Def : constant Node_Id := Discs.Element (D_Pos);
                                    D_T   : constant Node_Id := Disc_Tys.Element (D_Pos);
                                    DTI   : constant Type_Info := Get_Type_Info (Ctx, D_T);
                                    Key1  : constant Unsigned_64 := Make_Pair_Key (Full_Rec, D_Def);
                                    Key2  : constant Unsigned_64 := Make_Pair_Key (Probe_R, D_Def);
                                    Key   : constant Unsigned_64 := (if Ctx.Fields.Contains (Key1) then Key1 else Key2);
                                 begin
                                    if Ctx.Fields.Contains (Key) and then Node_Valid (AR.C2) then
                                       declare
                                          FE      : constant Field_Entry := Ctx.Fields.Element (Key);
                                          SPir    : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
                                          Aln     : constant Natural := Natural'Max (1, Elem_Storage_Align (DTI));
                                          FP      : constant String := Pir_Emit.Next_Reg (Ctx.E, "dp");
                                          LV      : Unbounded_String;
                                          ER      : Unbounded_String;
                                          Eq      : constant String := Pir_Emit.Next_Reg (Ctx.E, "deq");
                                          Nxt     : constant String := Pir_Emit.Next_Reg (Ctx.E, "din");
                                          Is_Bf   : constant Boolean :=
                                            FE.Has_Explicit_Offset
                                            and then FE.Bit_Size > 0
                                            and then FE.Bit_Size <= 64
                                            and then (FE.Bit_Offset /= 0
                                                      or else FE.Bit_Size not in 8 | 16 | 32 | 64
                                                      or else FE.Bit_Size < Elem_Storage_Size (DTI) * 8);
                                       begin
                                          if Ctx.Dyn_Sub_Lo.Contains (Assoc) then
                                             ER := To_Unbounded_String
                                               (Emit_Int_Convert
                                                  (Ctx, To_String (Ctx.Dyn_Sub_Lo.Element (Assoc)), "i64", SPir, DTI.Is_Unsigned));
                                          else
                                             declare
                                                EV : constant Expr_Val := Emit_Expr (Ctx, AR.C2, D_T);
                                             begin
                                                ER := To_Unbounded_String
                                                  (Emit_Int_Convert
                                                     (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), SPir, DTI.Is_Unsigned));
                                             end;
                                          end if;
                                          Pir_Emit.Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & To_String (XV.Reg) & ", " & Pir_Emit.Img (FE.Byte_Offset));
                                          if Is_Bf then
                                             declare
                                                Eff_Bits : constant Natural := Natural'Min (64, FE.Bit_Size);
                                                Eff_Span : constant Natural :=
                                                  Natural'Max (FE.Field_Size, (FE.Bit_Offset + Eff_Bits + 7) / 8);
                                                Mask_U64 : constant Unsigned_64 :=
                                                  (if Eff_Bits >= 64 then Unsigned_64'Last
                                                   else Shift_Left (Unsigned_64 (1), Eff_Bits) - 1);
                                                Mask_I64 : constant Integer_64 :=
                                                  (if Eff_Bits >= 64 then -1 else Integer_64 (Mask_U64));
                                                Msk_R    : constant String := Emit_Int_Const (Ctx, Mask_I64, "i64", "dbm");
                                                Raw64    : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbr");
                                                Sh       : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbs");
                                                VM       : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbv");
                                                Val64    : Unbounded_String;
                                                Need_Sxt : Boolean := not DTI.Is_Unsigned and then not Is_Enumeration (D_T);
                                             begin
                                                if Need_Sxt and then Ctx.Sem /= null and then Has_Sem (D_T) then
                                                   declare
                                                      DSI : constant Sem_Info_Rec := Get_Sem (Ctx.Sem.all, D_T);
                                                   begin
                                                      if DSI.Has_Static_Lo
                                                        and then DSI.Static_Lo.Kind = A95_Univ.SV_Int
                                                        and then A95_Univ.Fits_I64 (DSI.Static_Lo.Int_Val)
                                                      then
                                                         Need_Sxt := A95_Univ.To_I64 (DSI.Static_Lo.Int_Val) < 0;
                                                      end if;
                                                   end;
                                                end if;
                                                if Eff_Span <= 1 then
                                                   declare
                                                      B : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbb");
                                                   begin
                                                      Pir_Emit.Emit_Inst (Ctx.E, B & " = load.i8 " & FP & ", align 1");
                                                      Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & B);
                                                   end;
                                                elsif Eff_Span <= 2 then
                                                   declare
                                                      H : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbh");
                                                   begin
                                                      Pir_Emit.Emit_Inst (Ctx.E, H & " = load.i16 " & FP & ", align 1");
                                                      Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & H);
                                                   end;
                                                elsif Eff_Span <= 4 then
                                                   declare
                                                      W : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbw");
                                                   begin
                                                      Pir_Emit.Emit_Inst (Ctx.E, W & " = load.i32 " & FP & ", align 1");
                                                      Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = zext.i64 " & W);
                                                   end;
                                                else
                                                   Pir_Emit.Emit_Inst (Ctx.E, Raw64 & " = load.i64 " & FP & ", align 1");
                                                end if;
                                                if FE.Bit_Offset > 0 then
                                                   Pir_Emit.Emit_Inst (Ctx.E, Sh & " = shr.i64 " & Raw64 & ", " & Pir_Emit.Img (FE.Bit_Offset));
                                                else
                                                   Pir_Emit.Emit_Inst (Ctx.E, Sh & " = add.i64 " & Raw64 & ", 0");
                                                end if;
                                                if Eff_Bits < 64 then
                                                   Pir_Emit.Emit_Inst (Ctx.E, VM & " = and.i64 " & Sh & ", " & Msk_R);
                                                   Val64 := To_Unbounded_String (VM);
                                                else
                                                   Val64 := To_Unbounded_String (Sh);
                                                end if;
                                                if Eff_Bits < 64 and then Need_Sxt then
                                                   declare
                                                      S_Amt : constant Natural := 64 - Eff_Bits;
                                                      Sl    : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbsl");
                                                      Sr    : constant String := Pir_Emit.Next_Reg (Ctx.E, "dbsr");
                                                   begin
                                                      Pir_Emit.Emit_Inst (Ctx.E, Sl & " = shl.i64 " & To_String (Val64) & ", " & Pir_Emit.Img (S_Amt));
                                                      Pir_Emit.Emit_Inst (Ctx.E, Sr & " = sar.i64 " & Sl & ", " & Pir_Emit.Img (S_Amt));
                                                      Val64 := To_Unbounded_String (Sr);
                                                   end;
                                                end if;
                                                LV := To_Unbounded_String (Emit_Int_Convert (Ctx, To_String (Val64), "i64", SPir, DTI.Is_Unsigned));
                                             end;
                                          else
                                             declare
                                                LD : constant String := Pir_Emit.Next_Reg (Ctx.E, "dv");
                                             begin
                                                Pir_Emit.Emit_Inst (Ctx.E, LD & " = load." & SPir & " " & FP & ", align " & Pir_Emit.Img (Aln));
                                                LV := To_Unbounded_String (LD);
                                             end;
                                          end if;
                                          Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq." & SPir & " " & To_String (LV) & ", " & To_String (ER));
                                          Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = and.i8 " & To_String (Acc) & ", " & Eq);
                                          Acc := To_Unbounded_String (Nxt);
                                       end;
                                    end if;
                                 end Check_Disc_At;
                              begin
                                 if List_Length (Sels) = 0 then
                                    if A_Idx <= Natural (Discs.Length) then
                                       Check_Disc_At (A_Idx);
                                    end if;
                                 else
                                    for S_Idx in 1 .. List_Length (Sels) loop
                                       declare
                                          Sel    : constant Node_Id := List_Item (Sels, S_Idx);
                                          Sel_Nm : constant String := Low_Str (Name_Text (Get_Node (Sel).Name));
                                       begin
                                          for D_Pos in 1 .. Natural (Discs.Length) loop
                                             if Get_Node (Sel).Sem_Def = Discs.Element (D_Pos)
                                               or else Low_Str (Name_Text (Get_Node (Discs.Element (D_Pos)).Name)) = Sel_Nm
                                             then
                                                Check_Disc_At (D_Pos);
                                                exit;
                                             end if;
                                          end loop;
                                       end;
                                    end loop;
                                 end if;
                              end;
                           end loop;
                        end;
                     end if;
                     InR := Acc;
                  end;
               elsif MTI.Kind = TK_Scalar and then To_String (MTI.Pir_Type) = "ptr" then
                  -- Constrained access subtype membership (RM 4.5.2(30)):
                  -- null is always in any access subtype; non-null must match index/disc constraint.
                  declare
                     XV       : constant Expr_Val := Emit_Expr (Ctx, R.C1);
                     Constr   : Node_Id := Nil_Node_Id;
                     Acc_Base : Node_Id := Nil_Node_Id;
                     Des_T    : Node_Id := Nil_Node_Id;
                  begin
                     Find_Access_Constraint (MT, Constr, Acc_Base);
                     if Node_Valid (Acc_Base) and then Is_Access (Acc_Base) then
                        Des_T := Designated_Type (Acc_Base);
                     else
                        Des_T := Designated_Type (MT);
                     end if;
                     if Node_Valid (Constr)
                       and then Get_Node (Constr).Constraint_Kind = An_Index_Constraint
                       and then Node_Valid (Des_T)
                     then
                        declare
                           CR      : constant Node_Rec := Get_Node (Constr);
                           ND      : constant Natural  := Natural'Min (Max_Array_Dims, List_Length (CR.L1));
                           Is_Null : constant String   := Pir_Emit.Next_Reg (Ctx.E, "amn");
                           Chk_L   : constant String   := Pir_Emit.Next_Label (Ctx.E, "am_chk");
                           End_L   : constant String   := Pir_Emit.Next_Label (Ctx.E, "am_end");
                           Res_R   : constant String   := Pir_Emit.Next_Reg (Ctx.E, "amr");
                           Unp     : Expr_Val;
                           Acc     : Unbounded_String;
                        begin
                           Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & To_String (XV.Reg) & ", null");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Null & ", " & End_L & "(1), " & Chk_L);
                           Pir_Emit.Emit_Label (Ctx.E, Chk_L);
                           Acc := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "ami"));
                           A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, To_String (XV.Reg), Des_T, Unp);
                           for D in 1 .. ND loop
                              declare
                                 Rng_N  : constant Node_Id := List_Item (CR.L1, D);
                                 Exp_Lo : Unbounded_String;
                                 Exp_Hi : Unbounded_String;
                                 Act_Lo : constant String := To_String (Unp.First_Regs (D));
                                 Act_Hi : constant String := To_String (Unp.Last_Regs (D));
                              begin
                                 if Ctx.Dyn_Sub_Lo.Contains (Rng_N) and then Ctx.Dyn_Sub_Hi.Contains (Rng_N) then
                                    Exp_Lo := Ctx.Dyn_Sub_Lo.Element (Rng_N);
                                    Exp_Hi := Ctx.Dyn_Sub_Hi.Element (Rng_N);
                                 else
                                    declare
                                       RPir    : Unbounded_String;
                                       RLo     : Unbounded_String;
                                       RHi     : Unbounded_String;
                                       Idx_T   : constant Node_Id := Array_Index_Type (Des_T, D);
                                       Idx_Uns : constant Boolean :=
                                         (Node_Valid (Idx_T) and then Get_Type_Info (Ctx, Idx_T).Is_Unsigned
                                          and then not Get_Type_Info (Ctx, Idx_T).Has_Enum_Rep);
                                    begin
                                       Emit_Discrete_Range (Ctx, Rng_N, RPir, RLo, RHi);
                                       if Length (RLo) > 0 and then Length (RHi) > 0 then
                                          Exp_Lo := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RLo), To_String (RPir), Idx_Uns));
                                          Exp_Hi := To_Unbounded_String (Emit_Widen_To_I64 (Ctx, To_String (RHi), To_String (RPir), Idx_Uns));
                                       end if;
                                    end;
                                 end if;
                                 if Length (Exp_Lo) > 0 and then Length (Exp_Hi) > 0
                                   and then Act_Lo'Length > 0 and then Act_Hi'Length > 0
                                 then
                                    declare
                                       E1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "amf");
                                       E2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "aml");
                                       E12 : constant String := Pir_Emit.Next_Reg (Ctx.E, "amb");
                                       Nxt : constant String := Pir_Emit.Next_Reg (Ctx.E, "amn");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, E1  & " = cmp_eq.i64 " & Act_Lo & ", " & To_String (Exp_Lo));
                                       Pir_Emit.Emit_Inst (Ctx.E, E2  & " = cmp_eq.i64 " & Act_Hi & ", " & To_String (Exp_Hi));
                                       Pir_Emit.Emit_Inst (Ctx.E, E12 & " = and.i8 " & E1 & ", " & E2);
                                       Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = and.i8 " & To_String (Acc) & ", " & E12);
                                       Acc := To_Unbounded_String (Nxt);
                                    end;
                                 end if;
                              end;
                           end loop;
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & End_L & "(" & To_String (Acc) & ")");
                           Pir_Emit.Emit_Label (Ctx.E, End_L, Res_R & ": i8");
                           InR := To_Unbounded_String (Res_R);
                        end;
                     elsif Node_Valid (Constr)
                       and then Get_Node (Constr).Constraint_Kind = A_Discriminant_Constraint
                       and then Node_Valid (Des_T)
                     then
                        declare
                           CR      : constant Node_Rec := Get_Node (Constr);
                           Full_R  : constant Node_Id  := Full_Type_Decl (Des_T);
                           RT_Dum  : constant Type_Info := Get_Type_Info (Ctx, Full_R);
                           pragma Unreferenced (RT_Dum);
                           Probe_R : Node_Id := Full_R;
                           Discs   : Node_Vecs.Vector;
                           DTys    : Node_Vecs.Vector;
                           Is_Null : constant String := Pir_Emit.Next_Reg (Ctx.E, "adn");
                           Chk_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ad_chk");
                           End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ad_end");
                           Res_R   : constant String := Pir_Emit.Next_Reg (Ctx.E, "adr");
                           Acc     : Unbounded_String;
                        begin
                           for Step in 1 .. 16 loop
                              exit when not Node_Valid (Probe_R);
                              declare
                                 PR : constant Node_Rec := Get_Node (Probe_R);
                              begin
                                 if Node_Valid (PR.C1) and then Get_Node (PR.C1).Def_Kind = A_Known_Discriminant_Part then
                                    declare
                                       DL : constant List_Slice := Get_Node (PR.C1).L1;
                                    begin
                                       for DI in 1 .. List_Length (DL) loop
                                          declare
                                             DS  : constant Node_Id  := List_Item (DL, DI);
                                             DSR : constant Node_Rec := Get_Node (DS);
                                             DT  : constant Node_Id  := Resolve_Mark_Type (DSR.C1);
                                          begin
                                             for NI in 1 .. List_Length (DSR.L1) loop
                                                Discs.Append (List_Item (DSR.L1, NI));
                                                DTys.Append (DT);
                                             end loop;
                                          end;
                                       end loop;
                                    end;
                                    exit;
                                 elsif Node_Valid (PR.C2)
                                   and then Get_Node (PR.C2).Def_Kind = A_Type_Definition
                                   and then Get_Node (PR.C2).Type_Kind in
                                     A_Derived_Type_Definition | A_Derived_Record_Extension_Definition
                                   and then Node_Valid (Get_Node (PR.C2).C1)
                                 then
                                    declare
                                       Nxt : constant Node_Id := Full_Type_Decl (Resolve_Mark_Type (Get_Node (PR.C2).C1));
                                    begin
                                       exit when not Node_Valid (Nxt) or else Nxt = Probe_R;
                                       Probe_R := Nxt;
                                    end;
                                 else
                                    exit;
                                 end if;
                              end;
                           end loop;

                           Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & To_String (XV.Reg) & ", null");
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Null & ", " & End_L & "(1), " & Chk_L);
                           Pir_Emit.Emit_Label (Ctx.E, Chk_L);
                           Acc := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "adi"));
                           for A_Idx in 1 .. List_Length (CR.L1) loop
                              declare
                                 Assoc  : constant Node_Id  := List_Item (CR.L1, A_Idx);
                                 AR     : constant Node_Rec := Get_Node (Assoc);
                                 Expr_N : constant Node_Id  := (if AR.Elem_Kind = An_Association then AR.C2 else Assoc);
                                 D_Pos  : Natural := 0;
                              begin
                                 if AR.Elem_Kind = An_Association and then List_Length (AR.L1) > 0 then
                                    declare
                                       Sel    : constant Node_Id := List_Item (AR.L1, 1);
                                       Sel_Nm : constant String  := Name_Text (Get_Node (Sel).Name);
                                    begin
                                       for P in 1 .. Natural (Discs.Length) loop
                                          if Get_Node (Sel).Sem_Def = Discs.Element (P)
                                            or else Name_Text (Get_Node (Discs.Element (P)).Name) = Sel_Nm
                                          then
                                             D_Pos := P;
                                             exit;
                                          end if;
                                       end loop;
                                    end;
                                 elsif A_Idx <= Natural (Discs.Length) then
                                    D_Pos := A_Idx;
                                 end if;
                                 if D_Pos > 0 and then Node_Valid (Expr_N) then
                                    declare
                                       D_Def : constant Node_Id   := Discs.Element (D_Pos);
                                       D_T   : constant Node_Id   := DTys.Element (D_Pos);
                                       DTI   : constant Type_Info := Get_Type_Info (Ctx, D_T);
                                       Key1  : constant Unsigned_64 := Make_Pair_Key (Full_R, D_Def);
                                       Key2  : constant Unsigned_64 := Make_Pair_Key (Probe_R, D_Def);
                                       Key   : constant Unsigned_64 := (if Ctx.Fields.Contains (Key1) then Key1 else Key2);
                                    begin
                                       if Ctx.Fields.Contains (Key) then
                                          declare
                                             FE   : constant Field_Entry := Ctx.Fields.Element (Key);
                                             SPir : constant String := Elem_Storage_Pir_Type (Ctx, DTI);
                                             Aln  : constant Natural := Natural'Max (1, Elem_Storage_Align (DTI));
                                             FP   : constant String := Pir_Emit.Next_Reg (Ctx.E, "adp");
                                             LD   : constant String := Pir_Emit.Next_Reg (Ctx.E, "adv");
                                             ER   : Unbounded_String;
                                             Eq   : constant String := Pir_Emit.Next_Reg (Ctx.E, "adeq");
                                             Nxt  : constant String := Pir_Emit.Next_Reg (Ctx.E, "adn");
                                          begin
                                             if Ctx.Dyn_Sub_Lo.Contains (Assoc) then
                                                ER := To_Unbounded_String
                                                  (Emit_Int_Convert
                                                     (Ctx, To_String (Ctx.Dyn_Sub_Lo.Element (Assoc)), "i64", SPir, DTI.Is_Unsigned));
                                             else
                                                declare
                                                   EV : constant Expr_Val := Emit_Expr (Ctx, Expr_N, D_T);
                                                begin
                                                   ER := To_Unbounded_String
                                                     (Emit_Int_Convert
                                                        (Ctx, To_String (EV.Reg), To_String (EV.Pir_Type), SPir, DTI.Is_Unsigned));
                                                end;
                                             end if;
                                             Pir_Emit.Emit_Inst (Ctx.E, FP & " = ptr_add.i64 " & To_String (XV.Reg) & ", " & Pir_Emit.Img (FE.Byte_Offset));
                                             Pir_Emit.Emit_Inst (Ctx.E, LD & " = load." & SPir & " " & FP & ", align " & Pir_Emit.Img (Aln));
                                             Pir_Emit.Emit_Inst (Ctx.E, Eq & " = cmp_eq." & SPir & " " & LD & ", " & To_String (ER));
                                             Pir_Emit.Emit_Inst (Ctx.E, Nxt & " = and.i8 " & To_String (Acc) & ", " & Eq);
                                             Acc := To_Unbounded_String (Nxt);
                                          end;
                                       end if;
                                    end;
                                 end if;
                              end;
                           end loop;
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & End_L & "(" & To_String (Acc) & ")");
                           Pir_Emit.Emit_Label (Ctx.E, End_L, Res_R & ": i8");
                           InR := To_Unbounded_String (Res_R);
                        end;
                     else
                        InR := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "t1"));
                     end if;
                  end;
               else
                  InR := To_Unbounded_String (Emit_Int_Const (Ctx, 1, "i8", "t1"));
               end if;

               Res.Kind     := EK_Scalar;
               Res.Ada_Type := Bool_T;
               Res.Pir_Type := To_Unbounded_String ("i8");
               Res.Align    := 1;
               if Is_Not then
                  declare
                     NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "tno");
                  begin
                     Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & To_String (InR) & ", 1");
                     Res.Reg := To_Unbounded_String (NR);
                  end;
               else
                  Res.Reg := InR;
               end if;
               return Res;
            end;

         when A_Type_Conversion =>
            declare
               Dst_T    : constant Node_Id := Pick_Type (Ctx, Resolve_Mark_Type (R.C1), Pick_Type (Ctx, R.Sem_Type, Target_Type));
               DTI      : constant Type_Info := Get_Type_Info (Ctx, Dst_T);
               Is_UFix  : constant Boolean :=
                 Ctx.Sem /= null and then Node_Valid (R.C2)
                 and then Get_Node (R.C2).Sem_Type = Ctx.Sem.Std.Univ_Fixed_Decl;
               V        : constant Expr_Val := Emit_Expr (Ctx, R.C2, (if Is_UFix and then DTI.Is_Fixed then Dst_T else Nil_Node_Id));
            begin
               if DTI.Kind = TK_Scalar and then V.Kind = EK_Scalar then
                  -- RM 4.6(48), RM 3.10.2(12, 29), RM 12.3(11): Runtime accessibility check
                  -- when converting to a named general access-to-object type (access parameters,
                  -- access discriminants, 'Access operands, and generic instance bodies).
                  if Ctx.Enable_Checks and then Is_General_Access (Dst_T)
                    and then not Is_Anon_Access_Type (Ctx, Dst_T)
                  then
                     declare
                        Src_N   : Node_Id := R.C2;
                        Dyn_Reg : Unbounded_String;
                        Cont_N  : Node_Id := Nil_Node_Id;
                     begin
                        while Node_Valid (Src_N)
                          and then Get_Node (Src_N).Elem_Kind = An_Expression
                          and then Get_Node (Src_N).Expr_Kind = A_Parenthesized_Expression
                        loop
                           Src_N := Get_Node (Src_N).C1;
                        end loop;
                        if Node_Valid (Src_N)
                          and then Get_Node (Src_N).Elem_Kind = An_Expression
                          and then Get_Node (Src_N).Expr_Kind = A_Null_Literal
                        then
                           null; -- universal_access null always passes
                        elsif Find_Access_Param_Level_Reg (Ctx, Src_N, Follow_Deref => False, Reg => Dyn_Reg) then
                           Emit_Access_Level_Check (Ctx, Dst_T, To_String (Dyn_Reg), 0);
                        elsif Is_Access_Discriminant_Selection (Src_N, Cont_N) then
                           if Find_Access_Param_Level_Reg (Ctx, Cont_N, Follow_Deref => True, Reg => Dyn_Reg) then
                              Emit_Access_Level_Check (Ctx, Dst_T, To_String (Dyn_Reg), 0);
                           else
                              Emit_Access_Level_Check (Ctx, Dst_T, "", Accessibility_Level (Cont_N));
                           end if;
                        elsif Node_Valid (Src_N)
                          and then Get_Node (Src_N).Elem_Kind = An_Expression
                          and then Get_Node (Src_N).Expr_Kind = An_Attribute_Reference
                          and then Get_Node (Src_N).Attr_Kind = An_Access_Attribute
                        then
                           declare
                              Pfx_N : constant Node_Id := Get_Node (Src_N).C1;
                           begin
                              if Find_Access_Param_Level_Reg (Ctx, Pfx_N, Follow_Deref => True, Reg => Dyn_Reg) then
                                 Emit_Access_Level_Check (Ctx, Dst_T, To_String (Dyn_Reg), 0);
                              elsif Node_Valid (Pfx_N)
                                and then Get_Node (Pfx_N).Elem_Kind = An_Expression
                                and then Get_Node (Pfx_N).Expr_Kind = An_Explicit_Dereference
                                and then Is_Access_Discriminant_Selection (Get_Node (Pfx_N).C1, Cont_N)
                              then
                                 if Find_Access_Param_Level_Reg (Ctx, Cont_N, Follow_Deref => True, Reg => Dyn_Reg) then
                                    Emit_Access_Level_Check (Ctx, Dst_T, To_String (Dyn_Reg), 0);
                                 else
                                    Emit_Access_Level_Check (Ctx, Dst_T, "", Accessibility_Level (Cont_N));
                                 end if;
                              else
                                 Emit_Access_Level_Check (Ctx, Dst_T, "", Accessibility_Level (Pfx_N));
                              end if;
                           end;
                        else
                           declare
                              Src_T : constant Node_Id :=
                                Pick_Type (Ctx, (if Node_Valid (Src_N) then Get_Node (Src_N).Sem_Type else Nil_Node_Id), V.Ada_Type);
                           begin
                              if Node_Valid (Src_T) and then Is_Access_To_Object (Src_T)
                                and then not Is_Anon_Access_Type (Ctx, Src_T)
                                and then (Ctx.Sem = null or else not Is_Universal_Access (Ctx.Sem.all, Src_T))
                              then
                                 Emit_Access_Level_Check
                                   (Ctx, Dst_T, "", Accessibility_Level (Full_Type_Decl (Base_Type_Decl (Src_T))));
                              end if;
                           end;
                        end if;
                     end;
                  end if;

                  -- RM 4.6(42) & RM 3.9(2): Converting access-to-class-wide / access-to-ancestor
                  -- to access-to-tagged / constrained designated subtype requires runtime tag &
                  -- discriminant checks when non-null!
                  if Ctx.Enable_Checks and then Is_Access (Dst_T) and then Is_Access (V.Ada_Type) then
                     declare
                        Dst_Des : constant Node_Id := Designated_Type (Dst_T);
                        Src_Des : constant Node_Id := Designated_Type (V.Ada_Type);
                     begin
                        if Node_Valid (Dst_Des) and then Is_Tagged (Dst_Des) then
                           declare
                              Dst_Spec : constant Node_Id := Specific_Type_Of (Dst_Des);
                              Src_Spec : constant Node_Id :=
                                (if Node_Valid (Src_Des) then Specific_Type_Of (Src_Des) else Nil_Node_Id);
                           begin
                              if Is_Class_Wide (Src_Des)
                                or else not Node_Valid (Src_Spec)
                                or else not Is_Ancestor_Of (Dst_Spec, Src_Spec)
                              then
                                 declare
                                    Is_Null : constant String := Pir_Emit.Next_Reg (Ctx.E, "atn");
                                    Chk_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "at_ck");
                                    Done_L  : constant String := Pir_Emit.Next_Label (Ctx.E, "at_ok");
                                 begin
                                    Pir_Emit.Emit_Inst (Ctx.E, Is_Null & " = cmp_eq.ptr " & To_String (V.Reg) & ", null");
                                    Pir_Emit.Emit_Term (Ctx.E, "br " & Is_Null & ", " & Done_L & ", " & Chk_L);
                                    Pir_Emit.Emit_Label (Ctx.E, Chk_L);
                                    Emit_Tag_Check (Ctx, To_String (V.Reg), Dst_Spec, Exact => False);
                                    if not Pir_Emit.Is_Terminated (Ctx.E) then
                                       Pir_Emit.Emit_Term (Ctx.E, "jmp " & Done_L);
                                    end if;
                                    Pir_Emit.Emit_Label (Ctx.E, Done_L);
                                 end;
                              end if;
                           end;
                        end if;
                        Emit_Access_Desig_Disc_Check (Ctx, To_String (V.Reg), Dst_T);
                     end;
                  end if;

                  declare
                     Is_Base_Conv : constant Boolean :=
                       Node_Valid (R.C1)
                       and then Get_Node (R.C1).Elem_Kind = An_Expression
                       and then Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
                       and then Get_Node (R.C1).Attr_Kind = A_Base_Attribute;
                     CV : constant String := Emit_Typed_Scalar_Convert
                       (Ctx         => Ctx,
                        Val_Reg     => To_String (V.Reg),
                        Src_Type    => V.Ada_Type,
                        Src_Pir     => To_String (V.Pir_Type),
                        Dst_Type    => Dst_T,
                        Dst_Pir     => To_String (DTI.Pir_Type),
                        Check_Range => not Is_Base_Conv);
                  begin
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (CV);
                     Res.Ada_Type := Dst_T;
                     Res.Pir_Type := DTI.Pir_Type;
                     Res.Align    := DTI.Align;
                     return Res;
                  end;
               elsif DTI.Kind = TK_Class_Wide or else DTI.Is_Tagged then
                  -- View conversion on tagged / class-wide types (including Child'Class (Root_CW)!)
                  declare
                     Dst_Spec : constant Node_Id := Specific_Type_Of (Dst_T);
                     Src_Spec : constant Node_Id := Specific_Type_Of (V.Ada_Type);
                  begin
                     if Is_Class_Wide (V.Ada_Type)
                       or else not Is_Ancestor_Of (Dst_Spec, Src_Spec)
                     then
                        Emit_Tag_Check (Ctx, To_String (V.Reg), Dst_Spec, Exact => False);
                     end if;
                     -- RM 3.9(2) & RM 4.6(42): Constrained tagged / S'Class discriminant check
                     if Node_Valid (R.C1)
                       and then Get_Node (R.C1).Elem_Kind = An_Expression
                       and then Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
                       and then Get_Node (R.C1).Attr_Kind = A_Class_Attribute
                       and then Node_Valid (Get_Node (R.C1).C1)
                     then
                        declare
                           S_Sub : constant Node_Id := Resolve_Mark_Type (Get_Node (R.C1).C1);
                        begin
                           if Node_Valid (S_Sub) then
                              Emit_Record_Disc_Check (Ctx, To_String (V.Reg), S_Sub);
                           end if;
                        end;
                     elsif not Is_Class_Wide (Dst_T) then
                        Emit_Record_Disc_Check (Ctx, To_String (V.Reg), Dst_T);
                     end if;
                  end;
                  Res          := V;
                  Res.Ada_Type := Dst_T;
                  Res.Pir_Type := DTI.Pir_Type;
                  return Res;
               elsif DTI.Kind = TK_Constrained_Array then
                  declare
                     Src_TI  : constant Type_Info := Get_Type_Info (Ctx, V.Ada_Type);
                     Tgt_Arr : Expr_Val;
                  begin
                     Tgt_Arr.Kind     := EK_Addr;
                     Tgt_Arr.Ada_Type := Dst_T;
                     Tgt_Arr.NDims    := DTI.NDims;
                     for D in 1 .. DTI.NDims loop
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds
                          (Ctx, Tgt_Arr, D, Tgt_Arr.First_Regs (D), Tgt_Arr.Last_Regs (D));
                     end loop;
                     A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Tgt_Arr, V, DTI.NDims);
                     -- Convert between bit-packed and unpacked Boolean arrays (RM 4.6)
                     if Src_TI.Is_Bit_Packed /= DTI.Is_Bit_Packed then
                        declare
                           Tot_E   : Unbounded_String;
                           Tot_B   : Unbounded_String;
                           Alloc_B : Unbounded_String;
                           Alloc_S : constant String := Pir_Emit.Next_Reg (Ctx.E, "acsz");
                           New_Ptr : Unbounded_String;
                           IV_Slot : constant String := Pir_Emit.Next_Reg (Ctx.E, "aciv");
                           Hdr_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ac_h");
                           Bdy_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ac_b");
                           End_L   : constant String := Pir_Emit.Next_Label (Ctx.E, "ac_e");
                           Cur_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "aci");
                           Cond    : constant String := Pir_Emit.Next_Reg (Ctx.E, "acc");
                           Nxt_I   : constant String := Pir_Emit.Next_Reg (Ctx.E, "acn");
                        begin
                           A95_CG_Expr.Arrays.Emit_Array_Byte_Size
                             (Ctx, Tgt_Arr.First_Regs, Tgt_Arr.Last_Regs, DTI.NDims, 1, Tot_E, Tot_B);
                           if DTI.Is_Bit_Packed then
                              declare
                                 P7 : constant String := Pir_Emit.Next_Reg (Ctx.E, "acp7");
                                 Bs : constant String := Pir_Emit.Next_Reg (Ctx.E, "acbs");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, P7 & " = add.i64 " & To_String (Tot_E) & ", 7");
                                 Pir_Emit.Emit_Inst (Ctx.E, Bs & " = shr.i64 " & P7 & ", 3");
                                 Alloc_B := To_Unbounded_String (Bs);
                              end;
                           else
                              Alloc_B := Tot_E;
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, Alloc_S & " = max_s.i64 " & To_String (Alloc_B) & ", 1");
                           Emit_Call_Or_Invoke (Ctx, "@__ada_ss_alloc", Alloc_S & ", 1", "ptr", New_Ptr);
                           if DTI.Is_Bit_Packed then
                              declare
                                 Has_Z : constant String := Pir_Emit.Next_Reg (Ctx.E, "achz");
                                 Z_Do  : constant String := Pir_Emit.Next_Label (Ctx.E, "acz_d");
                                 Z_Dn  : constant String := Pir_Emit.Next_Label (Ctx.E, "acz_e");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, Has_Z & " = cmp_gt_s.i64 " & To_String (Alloc_B) & ", 0");
                                 Pir_Emit.Emit_Term (Ctx.E, "br " & Has_Z & ", " & Z_Do & ", " & Z_Dn);
                                 Pir_Emit.Emit_Label (Ctx.E, Z_Do);
                                 Pir_Emit.Emit_Inst (Ctx.E, "memset " & To_String (New_Ptr) & ", 0, " & To_String (Alloc_B) & ", align 1");
                                 Pir_Emit.Emit_Term (Ctx.E, "jmp " & Z_Dn);
                                 Pir_Emit.Emit_Label (Ctx.E, Z_Dn);
                              end;
                           end if;
                           Pir_Emit.Emit_Entry_Alloca (Ctx.E, IV_Slot & " = alloca.ptr 8, align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 0, " & IV_Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                           Pir_Emit.Emit_Label (Ctx.E, Hdr_L);
                           Pir_Emit.Emit_Inst (Ctx.E, Cur_I & " = load.i64 " & IV_Slot & ", align 8");
                           Pir_Emit.Emit_Inst (Ctx.E, Cond & " = cmp_lt_s.i64 " & Cur_I & ", " & To_String (Tot_E));
                           Pir_Emit.Emit_Term (Ctx.E, "br " & Cond & ", " & Bdy_L & ", " & End_L);
                           Pir_Emit.Emit_Label (Ctx.E, Bdy_L);
                           if Src_TI.Is_Bit_Packed then
                              -- Unpack bit -> byte
                              declare
                                 S_Idx : Unbounded_String := To_Unbounded_String (Cur_I);
                                 Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "aub");
                                 Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "auo");
                                 B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "au8");
                                 SP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "aup");
                                 SV    : constant String := Pir_Emit.Next_Reg (Ctx.E, "auv");
                                 Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "aus");
                                 Bt    : constant String := Pir_Emit.Next_Reg (Ctx.E, "aut");
                                 DP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "aud");
                              begin
                                 if V.Is_Bit_Packed and then Length (V.Bit_Idx_Reg) > 0 then
                                    declare
                                       Adj : constant String := Pir_Emit.Next_Reg (Ctx.E, "aua");
                                    begin
                                       Pir_Emit.Emit_Inst (Ctx.E, Adj & " = add.i64 " & To_String (V.Bit_Idx_Reg) & ", " & Cur_I);
                                       S_Idx := To_Unbounded_String (Adj);
                                    end;
                                 end if;
                                 Pir_Emit.Emit_Inst (Ctx.E, Byt & " = shr.i64 " & To_String (S_Idx) & ", 3");
                                 Pir_Emit.Emit_Inst (Ctx.E, Bit & " = and.i64 " & To_String (S_Idx) & ", 7");
                                 Pir_Emit.Emit_Inst (Ctx.E, B8 & " = trunc.i8 " & Bit);
                                 Pir_Emit.Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & To_String (V.Reg) & ", " & Byt);
                                 Pir_Emit.Emit_Inst (Ctx.E, SV & " = load.i8 " & SP & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Sh & " = shr.i8 " & SV & ", " & B8);
                                 Pir_Emit.Emit_Inst (Ctx.E, Bt & " = and.i8 " & Sh & ", 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (New_Ptr) & ", " & Cur_I);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & Bt & ", " & DP & ", align 1");
                              end;
                           else
                              -- Pack byte -> bit
                              declare
                                 SP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "aps");
                                 SV    : constant String := Pir_Emit.Next_Reg (Ctx.E, "apv");
                                 Bt    : constant String := Pir_Emit.Next_Reg (Ctx.E, "apt");
                                 Byt   : constant String := Pir_Emit.Next_Reg (Ctx.E, "apb");
                                 Bit   : constant String := Pir_Emit.Next_Reg (Ctx.E, "apo");
                                 B8    : constant String := Pir_Emit.Next_Reg (Ctx.E, "ap8");
                                 DP    : constant String := Pir_Emit.Next_Reg (Ctx.E, "apd");
                                 OldB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "apw");
                                 Msk   : constant String := Pir_Emit.Next_Reg (Ctx.E, "apm");
                                 Inv   : constant String := Pir_Emit.Next_Reg (Ctx.E, "api");
                                 Clr   : constant String := Pir_Emit.Next_Reg (Ctx.E, "apc");
                                 Sh    : constant String := Pir_Emit.Next_Reg (Ctx.E, "aph");
                                 NewB  : constant String := Pir_Emit.Next_Reg (Ctx.E, "apn");
                              begin
                                 Pir_Emit.Emit_Inst (Ctx.E, SP & " = ptr_add.i64 " & To_String (V.Reg) & ", " & Cur_I);
                                 Pir_Emit.Emit_Inst (Ctx.E, SV & " = load.i8 " & SP & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Bt & " = and.i8 " & SV & ", 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Byt & " = shr.i64 " & Cur_I & ", 3");
                                 Pir_Emit.Emit_Inst (Ctx.E, Bit & " = and.i64 " & Cur_I & ", 7");
                                 Pir_Emit.Emit_Inst (Ctx.E, B8 & " = trunc.i8 " & Bit);
                                 Pir_Emit.Emit_Inst (Ctx.E, DP & " = ptr_add.i64 " & To_String (New_Ptr) & ", " & Byt);
                                 Pir_Emit.Emit_Inst (Ctx.E, OldB & " = load.i8 " & DP & ", align 1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Msk & " = shl.i8 1, " & B8);
                                 Pir_Emit.Emit_Inst (Ctx.E, Inv & " = xor.i8 " & Msk & ", -1");
                                 Pir_Emit.Emit_Inst (Ctx.E, Clr & " = and.i8 " & OldB & ", " & Inv);
                                 Pir_Emit.Emit_Inst (Ctx.E, Sh & " = shl.i8 " & Bt & ", " & B8);
                                 Pir_Emit.Emit_Inst (Ctx.E, NewB & " = or.i8 " & Clr & ", " & Sh);
                                 Pir_Emit.Emit_Inst (Ctx.E, "store.i8 " & NewB & ", " & DP & ", align 1");
                              end;
                           end if;
                           Pir_Emit.Emit_Inst (Ctx.E, Nxt_I & " = add.i64 " & Cur_I & ", 1");
                           Pir_Emit.Emit_Inst (Ctx.E, "store.i64 " & Nxt_I & ", " & IV_Slot & ", align 8");
                           Pir_Emit.Emit_Term (Ctx.E, "jmp " & Hdr_L);
                           Pir_Emit.Emit_Label (Ctx.E, End_L);
                           Res.Kind          := EK_Slice;
                           Res.Reg           := New_Ptr;
                           Res.Ada_Type      := Dst_T;
                           Res.Pir_Type      := To_Unbounded_String ("ptr");
                           Res.Align         := 1;
                           Res.NDims         := DTI.NDims;
                           Res.First_Regs    := Tgt_Arr.First_Regs;
                           Res.Last_Regs     := Tgt_Arr.Last_Regs;
                           Res.Is_Bit_Packed := DTI.Is_Bit_Packed;
                           return Res;
                        end;
                     end if;
                     Res            := V;
                     Res.Kind       := EK_Slice;
                     Res.Ada_Type   := Dst_T;
                     Res.Pir_Type   := To_Unbounded_String ("ptr");
                     Res.NDims      := DTI.NDims;
                     Res.First_Regs := Tgt_Arr.First_Regs;
                     Res.Last_Regs  := Tgt_Arr.Last_Regs;
                     return Res;
                  end;
               elsif DTI.Kind = TK_Unconstrained_Array then
                  Emit_Uncon_Array_Conv_Checks (Ctx, Res, V, Dst_T);
                  return Res;
               elsif DTI.Kind = TK_Record and then not DTI.Is_Tagged
                 and then V.Kind = EK_Addr
                 and then Node_Valid (V.Ada_Type)
                 and then Base_Type_Decl (Dst_T) /= Base_Type_Decl (V.Ada_Type)
               then
                  -- RM 13.6: Untagged derived record conversion (handles change of representation)
                  declare
                     Sz  : constant Natural := Natural'Max (1, DTI.Byte_Size);
                     Aln : constant Natural := Natural'Max (1, DTI.Align);
                     Tmp : constant String  := Pir_Emit.Next_Reg (Ctx.E, "rcv");
                  begin
                     Pir_Emit.Emit_Entry_Alloca
                       (Ctx.E, Tmp & " = alloca.ptr " & Pir_Emit.Img (Sz) & ", align " & Pir_Emit.Img (Aln));
                     Pir_Emit.Emit_Inst
                       (Ctx.E, "memset " & Tmp & ", 0, " & Pir_Emit.Img (Sz) & ", align " & Pir_Emit.Img (Aln));
                     A95_CG_Expr.Composite.Emit_Copy_Composite
                       (Ctx, Tmp, V, Dst_T, Is_Assign => False, Register_Fin => False);
                     Emit_Record_Disc_Check (Ctx, Tmp, Dst_T);
                     Res.Kind     := EK_Addr;
                     Res.Reg      := To_Unbounded_String (Tmp);
                     Res.Ada_Type := Dst_T;
                     Res.Pir_Type := DTI.Pir_Type;
                     Res.Align    := Aln;
                     return Res;
                  end;
               else
                  if DTI.Kind = TK_Record and then V.Kind = EK_Addr then
                     Emit_Record_Disc_Check (Ctx, To_String (V.Reg), Dst_T);
                  end if;
                  Res          := V;
                  Res.Ada_Type := Dst_T;
                  Res.Pir_Type := DTI.Pir_Type;
                  return Res;
               end if;
            end;

         when A_Qualified_Expression =>
            declare
               QT  : constant Node_Id := Pick_Type (Ctx, Resolve_Mark_Type (R.C1), Pick_Type (Ctx, R.Sem_Type, Target_Type));
               QTI : constant Type_Info := Get_Type_Info (Ctx, QT);
               V   : constant Expr_Val := Emit_Expr (Ctx, R.C2, QT);
            begin
               if QTI.Kind = TK_Scalar and then V.Kind = EK_Scalar then
                  declare
                     CV : constant String := Emit_Typed_Scalar_Convert
                       (Ctx         => Ctx,
                        Val_Reg     => To_String (V.Reg),
                        Src_Type    => V.Ada_Type,
                        Src_Pir     => To_String (V.Pir_Type),
                        Dst_Type    => QT,
                        Dst_Pir     => To_String (QTI.Pir_Type),
                        Check_Range => True);
                  begin
                     Res.Kind     := EK_Scalar;
                     Res.Reg      := To_Unbounded_String (CV);
                     Res.Ada_Type := QT;
                     Res.Pir_Type := QTI.Pir_Type;
                     Res.Align    := QTI.Align;
                     return Res;
                  end;
               elsif QTI.Is_Tagged and then not Is_Class_Wide (QT) and then Is_Class_Wide (V.Ada_Type) then
                  Emit_Tag_Check (Ctx, To_String (V.Reg), QT, Exact => True);
               elsif QTI.Kind = TK_Record and then V.Kind = EK_Addr and then Ctx.Enable_Checks then
                  Emit_Record_Disc_Check (Ctx, To_String (V.Reg), QT);
               elsif QTI.Kind = TK_Constrained_Array and then Ctx.Enable_Checks then
                  -- RM 4.7(4): Qualified expression on constrained array requires EXACT bounds (no sliding!)
                  declare
                     Tgt_Arr : Expr_Val;
                  begin
                     Tgt_Arr.Kind     := EK_Addr;
                     Tgt_Arr.Ada_Type := QT;
                     Tgt_Arr.NDims    := QTI.NDims;
                     for D in 1 .. QTI.NDims loop
                        declare
                           SF, SL, TF, TL : Unbounded_String;
                           B1  : constant String := Pir_Emit.Next_Reg (Ctx.E, "qbf");
                           B2  : constant String := Pir_Emit.Next_Reg (Ctx.E, "qbl");
                           Bad : constant String := Pir_Emit.Next_Reg (Ctx.E, "qbad");
                        begin
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, V, D, SF, SL);
                           A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, Tgt_Arr, D, TF, TL);
                           Pir_Emit.Emit_Inst (Ctx.E, B1 & " = cmp_ne.i64 " & To_String (SF) & ", " & To_String (TF));
                           Pir_Emit.Emit_Inst (Ctx.E, B2 & " = cmp_ne.i64 " & To_String (SL) & ", " & To_String (TL));
                           Pir_Emit.Emit_Inst (Ctx.E, Bad & " = or.i8 " & B1 & ", " & B2);
                           Emit_Check_Fail_If (Ctx, Bad, Constraint_Error_Tag (Ctx));
                        end;
                     end loop;
                  end;
               end if;
               Res := V;
               if QTI.Kind = TK_Unconstrained_Array
                 and then V.Kind in EK_Addr | EK_Slice
                 and then Length (Res.First_Regs (1)) = 0
               then
                  declare
                     ND : constant Positive :=
                       (if V.NDims > 0 then V.NDims
                        elsif QTI.NDims > 0 then QTI.NDims
                        else 1);
                  begin
                     Res.NDims := ND;
                     for D in 1 .. ND loop
                        A95_CG_Expr.Arrays.Get_Array_Dim_Bounds (Ctx, V, D, Res.First_Regs (D), Res.Last_Regs (D));
                     end loop;
                  end;
               end if;
               Res.Ada_Type := QT;
               return Res;
            end;

         when A_Function_Call =>
            if Is_Predefined_Op_Call (Expr) then
               return Emit_Predefined_Op (Ctx, Expr, Target_Type);
            else
               -- RM 3.5(28, 40): T'Wide_Image(X) and T'Wide_Value(S) are parsed as
               -- A_Function_Call whose prefix R.C1 is An_Attribute_Reference.
               if Node_Valid (R.C1)
                 and then Get_Node (R.C1).Elem_Kind = An_Expression
                 and then Get_Node (R.C1).Expr_Kind = An_Attribute_Reference
               then
                  declare
                     Attr_R : constant Node_Rec := Get_Node (R.C1);
                  begin
                     if Attr_R.Attr_Kind = A_Wide_Value_Attribute
                       and then Try_Emit_Wide_Value_Attr (Ctx, Attr_R.C1, R.L1, Res)
                     then
                        return Res;
                     elsif Attr_R.Attr_Kind = A_Wide_Image_Attribute then
                        Res := A95_CG_Expr.Call.Emit_Subp_Call (Ctx, Expr, Is_Func => True);
                        Widen_String_Slice_To_Wide (Ctx, Res);
                        return Res;
                     end if;
                  end;
               end if;

               -- RM 4.5.2(14): For a non-limited tagged record extension that inherits
               -- its parent's user-defined "=" without overriding it, "=" must combine
               -- the parent's user-defined "=" with component equality of the extension!
               if List_Length (R.L1) = 2 and then Node_Valid (R.C1) then
                  declare
                     C1R     : constant Node_Rec := Get_Node (R.C1);
                     Op_Nm   : constant String   := Name_Text (C1R.Name);
                     Is_Eq   : constant Boolean  := (Op_Nm = """=""");
                     Is_Neq  : constant Boolean  := (Op_Nm = """/=""");
                  begin
                     if Is_Eq or else Is_Neq then
                        declare
                           A1    : constant Node_Id := Get_Node (List_Item (R.L1, 1)).C2;
                           A2    : constant Node_Id := Get_Node (List_Item (R.L1, 2)).C2;
                           T1    : constant Node_Id := (if Node_Valid (A1) then Full_Type_Decl (Base_Type_Decl (Get_Node (A1).Sem_Type)) else Nil_Node_Id);
                           Cal   : Node_Id := Nil_Node_Id;
                           Is_Inh_Ext : Boolean := False;
                        begin
                           if Node_Valid (T1) and then Get_Type_Info (Ctx, T1).Kind = TK_Record
                             and then Get_Type_Info (Ctx, T1).Is_Tagged
                             and then not Is_Limited (T1)
                           then
                              if Node_Valid (C1R.Sem_Def) then
                                 Cal := Decl_Of_Def_Name (C1R.Sem_Def);
                              elsif Node_Valid (C1R.Sem_Decl) then
                                 Cal := C1R.Sem_Decl;
                              end if;
                              if Node_Valid (Cal) then
                                 declare
                                    Cal_R : constant Node_Rec := Get_Node (Cal);
                                 begin
                                    if Cal_R.Is_Part_Of_Inherited then
                                       Is_Inh_Ext := True;
                                    elsif Cal_R.Is_Implicit_Neq and then Node_Valid (Cal_R.Sem_Extra) then
                                       if Get_Node (Cal_R.Sem_Extra).Is_Part_Of_Inherited then
                                          Is_Inh_Ext := True;
                                       elsif List_Length (Get_Node (Cal_R.Sem_Extra).L1) >= 1 then
                                          declare
                                             P1T : constant Node_Id :=
                                               Full_Type_Decl (Base_Type_Decl (Resolve_Mark_Type (Get_Node (List_Item (Get_Node (Cal_R.Sem_Extra).L1, 1)).C1)));
                                          begin
                                             Is_Inh_Ext := Node_Valid (P1T) and then P1T /= T1;
                                          end;
                                       end if;
                                    elsif List_Length (Cal_R.L1) >= 1 then
                                       declare
                                          P1T : constant Node_Id :=
                                            Full_Type_Decl (Base_Type_Decl (Resolve_Mark_Type (Get_Node (List_Item (Cal_R.L1, 1)).C1)));
                                       begin
                                          Is_Inh_Ext := Node_Valid (P1T) and then P1T /= T1;
                                       end;
                                    end if;
                                 end;
                              end if;
                              if Is_Inh_Ext then
                                 declare
                                    LV  : constant Expr_Val := Emit_Expr (Ctx, A1, T1);
                                    RV  : constant Expr_Val := Emit_Expr (Ctx, A2, T1);
                                    EqR : constant String   :=
                                      A95_CG_Expr.Composite.Emit_Record_Equal (Ctx, To_String (LV.Reg), To_String (RV.Reg), T1);
                                 begin
                                    Res.Kind     := EK_Scalar;
                                    Res.Ada_Type := (if Ctx.Sem /= null then Ctx.Sem.Std.Boolean_Decl else Nil_Node_Id);
                                    Res.Pir_Type := To_Unbounded_String ("i8");
                                    Res.Align    := 1;
                                    if Is_Neq then
                                       declare
                                          NR : constant String := Pir_Emit.Next_Reg (Ctx.E, "rne");
                                       begin
                                          Pir_Emit.Emit_Inst (Ctx.E, NR & " = xor.i8 " & EqR & ", 1");
                                          Res.Reg := To_Unbounded_String (NR);
                                       end;
                                    else
                                       Res.Reg := To_Unbounded_String (EqR);
                                    end if;
                                    return Res;
                                 end;
                              end if;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               return A95_CG_Expr.Call.Emit_Subp_Call (Ctx, Expr, Is_Func => True);
            end if;

         when others =>
            return Res;
      end case;
   end Emit_Expr;

   function Emit_LValue (Ctx : in out Context; Node : Node_Id) return Expr_Val is
      Res : Expr_Val;
      R   : Node_Rec;
   begin
      if not Node_Valid (Node) then
         return Res;
      end if;
      R := Get_Node (Node);

      case R.Expr_Kind is
         when An_Identifier =>
            return Emit_Ident_Or_Ref (Ctx, Node, R.Sem_Def, As_LValue => True, Target_Type => Nil_Node_Id);

         when A_Selected_Component =>
            if Is_Package_Or_Expanded_Ref (Node) then
               declare
                  Def : Node_Id := R.Sem_Def;
               begin
                  if not Node_Valid (Def) and then Node_Valid (R.C2) then
                     Def := Get_Node (R.C2).Sem_Def;
                  end if;
                  return Emit_Ident_Or_Ref (Ctx, Node, Def, As_LValue => True, Target_Type => Nil_Node_Id);
               end;
            else
               return A95_CG_Expr.Composite.Emit_Selected_Component (Ctx, Node, As_LValue => True);
            end if;

         when An_Indexed_Component =>
            return A95_CG_Expr.Arrays.Emit_Indexed_Component (Ctx, Node, As_LValue => True);

         when A_Slice =>
            return A95_CG_Expr.Arrays.Emit_Slice (Ctx, Node);

         when An_Explicit_Dereference =>
            declare
               PV    : constant Expr_Val := Emit_Expr (Ctx, R.C1);
               Des_T : Node_Id :=
                 (if Node_Valid (R.Sem_Type) then R.Sem_Type else Designated_Type (PV.Ada_Type));
            begin
               -- RM 3.8(9): Preserve constrained designated subtype indication from access type
               -- (e.g. `type Dyn_Int_Ptr is access Integer range 1 .. M; PI.all := 50;`)!
               if Node_Valid (PV.Ada_Type) then
                  declare
                     Acc_Full : constant Node_Id := Full_Type_Decl (PV.Ada_Type);
                  begin
                     if Node_Valid (Acc_Full) and then Node_Valid (Get_Node (Acc_Full).C2)
                       and then Get_Node (Get_Node (Acc_Full).C2).Def_Kind = A_Type_Definition
                       and then Get_Node (Get_Node (Acc_Full).C2).Type_Kind = An_Access_Type_Definition
                     then
                        declare
                           Des_Sub : constant Node_Id := Get_Node (Get_Node (Acc_Full).C2).C1;
                        begin
                           if Node_Valid (Des_Sub)
                             and then Get_Node (Des_Sub).Def_Kind = A_Subtype_Indication
                             and then Node_Valid (Get_Node (Des_Sub).C2)
                           then
                              Des_T := Des_Sub;
                           end if;
                        end;
                     end if;
                  end;
               end if;
               declare
                  DTI : constant Type_Info := Get_Type_Info (Ctx, Des_T);
               begin
                  Emit_Null_Check (Ctx, To_String (PV.Reg));
                  if DTI.Kind = TK_Unconstrained_Array
                    or else (DTI.Kind = TK_Constrained_Array and then DTI.Is_Dynamic)
                  then
                     A95_CG_Expr.Arrays.Emit_Unpack_Arr_Desc (Ctx, To_String (PV.Reg), Des_T, Res);
                     return Res;
                  else
                     Res.Kind     := (if DTI.Kind = TK_Fat_Subp then EK_Fat_Subp else EK_Addr);
                     Res.Reg      := PV.Reg;
                     Res.Ada_Type := Des_T;
                     Res.Pir_Type := DTI.Pir_Type;
                     Res.Align    := Elem_Storage_Align (DTI);
                     return Res;
                  end if;
               end;
            end;

         when A_Type_Conversion =>
            declare
               Dst_T : constant Node_Id := Resolve_Mark_Type (R.C1);
               LV    : Expr_Val := Emit_LValue (Ctx, R.C2);
            begin
               if Node_Valid (Dst_T) then
                  declare
                     DTI : constant Type_Info := Get_Type_Info (Ctx, Dst_T);
                  begin
                     if Is_Tagged (Dst_T) or else Is_Class_Wide (Dst_T) then
                        declare
                           Dst_Spec : constant Node_Id := Specific_Type_Of (Dst_T);
                           Src_Spec : constant Node_Id := Specific_Type_Of (LV.Ada_Type);
                        begin
                           if Is_Class_Wide (LV.Ada_Type)
                             or else not Is_Ancestor_Of (Dst_Spec, Src_Spec)
                           then
                              Emit_Tag_Check (Ctx, To_String (LV.Reg), Dst_Spec, Exact => False);
                           end if;
                        end;
                        LV.Ada_Type := Dst_T;
                     elsif DTI.Kind = TK_Unconstrained_Array then
                        declare
                           Checked : Expr_Val;
                        begin
                           Emit_Uncon_Array_Conv_Checks (Ctx, Checked, LV, Dst_T);
                           return Checked;
                        end;
                     elsif DTI.Kind = TK_Constrained_Array then
                        declare
                           Tgt_Arr : Expr_Val;
                        begin
                           Tgt_Arr.Kind     := EK_Addr;
                           Tgt_Arr.Ada_Type := Dst_T;
                           Tgt_Arr.NDims    := DTI.NDims;
                           for D in 1 .. DTI.NDims loop
                              A95_CG_Expr.Arrays.Get_Array_Dim_Bounds
                                (Ctx, Tgt_Arr, D, Tgt_Arr.First_Regs (D), Tgt_Arr.Last_Regs (D));
                           end loop;
                           A95_CG_Expr.Arrays.Emit_Array_Length_Check (Ctx, Tgt_Arr, LV, DTI.NDims);
                           LV.Kind       := EK_Slice;
                           LV.Ada_Type   := Dst_T;
                           LV.NDims      := DTI.NDims;
                           LV.First_Regs := Tgt_Arr.First_Regs;
                           LV.Last_Regs  := Tgt_Arr.Last_Regs;
                        end;
                     else
                        LV.Ada_Type := Dst_T;
                     end if;
                  end;
               end if;
               return LV;
            end;

         when A_Parenthesized_Expression =>
            return Emit_LValue (Ctx, R.C1);

         when others =>
            -- Function call returning a composite or access value used as prefix
            return Emit_Expr (Ctx, Node);
      end case;
   end Emit_LValue;

end A95_CG_Expr;
