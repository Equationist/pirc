-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT

with Text_IO;
with A83_Strings; use A83_Strings;
with Unchecked_Conversion;
with DIANATBL;
with Ada_Sym_Util;

package body Diana_Util is

   package Long_Float_IO is new Text_IO.Float_IO (Long_Float);

   type UDigit_Pair is record
      D1 : SHORT;
      D2 : SHORT;
   end record;
   pragma Pack (UDigit_Pair);
   for UDigit_Pair'Size use 32;

   function To_UDigit_Pair is new Unchecked_Conversion (TREE, UDigit_Pair);

   U64_Sign_Bit  : constant Unsigned_64 := U64_From_Halves (16#8000_0000#, 0);
   U64_Pos_Inf   : constant Unsigned_64 := U64_From_Halves (16#7FF0_0000#, 0);
   U64_Neg_Inf   : constant Unsigned_64 := U64_From_Halves (16#FFF0_0000#, 0);
   U64_Mant_Mask : constant Unsigned_64 := U64_From_Halves (16#000F_FFFF#, 16#FFFF_FFFF#);
   U64_Exp_Mask  : constant Unsigned_64 := To_U64 (16#7FF#);
   U64_10000     : constant Unsigned_64 := To_U64 (10000);
   U64_Two_52    : constant Unsigned_64 := Shift_Left (U64_One, 52);
   U64_Two_53    : constant Unsigned_64 := Shift_Left (U64_One, 53);

   Max_Big_Limbs : constant Natural := 520;
   Decode_Cap    : constant Natural := 512;
   type Big_Limb_Arr is array (1 .. Max_Big_Limbs) of Natural;

   function Short_To_U16 (S : SHORT) return Unsigned_32 is
      V : constant Long_Integer := Long_Integer (S);
   begin
      if V < 0 then
         return Unsigned_32 (V + 65536);
      else
         return Unsigned_32 (V);
      end if;
   end Short_To_U16;

   function Rec_Disc_S (BT : TREE) return TREE is
   begin
      if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
         return D (SM_DISCRIMINANT_S, BT);
      end if;
      return CONST_VOID;
   end Rec_Disc_S;

   -- Unified base-10000 DIANA DN_NUM_VAL limb decoder (replaces 4 duplicated decoders)
   procedure Decode_Num_Val_Limbs
     (Node        : TREE;
      Limbs       : out Big_Limb_Arr;
      Len         : out Natural;
      Is_Neg      : out Boolean;
      Trunc       : out Boolean;
      Skip_Low    : Natural := 0;
      Total_Limbs : out Natural)
   is
   begin
      Limbs       := (others => 0);
      Len         := 1;
      Is_Neg      := False;
      Trunc       := False;
      Total_Limbs := 1;
      if Is_Void_Tree (Node) or else KIND (Node) /= DN_NUM_VAL then
         return;
      end if;
      if Node.TLN = 0 then
         declare
            V : Integer := Integer (Node.TPG);
         begin
            if V < 0 then
               Is_Neg := True;
               V := -V;
            end if;
            if V >= 10000 then
               Total_Limbs := 2;
            end if;
            if Skip_Low = 0 then
               Limbs (1) := V mod 10000;
               if V >= 10000 then
                  Limbs (2) := V / 10000;
                  Len := 2;
               end if;
            elsif Skip_Low = 1 then
               Limbs (1) := V / 10000;
               Len := 1;
            end if;
         end;
         return;
      end if;
      declare
         Hdr      : constant TREE := DABS (0, Node);
         Wlen     : constant Integer := Integer (Hdr.TLN);
         Highest  : Natural := 1;
         Out_High : Natural := 1;
      begin
         if Wlen <= 0 then
            return;
         end if;
         for J in 1 .. Wlen loop
            declare
               Pair : constant UDigit_Pair := To_UDigit_Pair (DABS (J, Node));
               D1   : Integer := Integer (Pair.D1);
               D2   : constant Integer := Integer (Pair.D2);
               Idx1 : constant Natural := Natural (J * 2 - 1);
               Idx2 : constant Natural := Natural (J * 2);
            begin
               if J = 1 and then D1 >= 10000 then
                  D1 := D1 - 10000;
                  Is_Neg := True;
               end if;
               if D1 < 0 then D1 := 0; end if;
               if D1 /= 0 then Highest := Idx1; end if;
               if D2 > 0 then Highest := Idx2; end if;
               if Idx1 > Skip_Low then
                  declare
                     Dst : constant Natural := Idx1 - Skip_Low;
                  begin
                     if Dst <= Decode_Cap then
                        Limbs (Dst) := D1;
                        if D1 /= 0 and then Dst > Out_High then Out_High := Dst; end if;
                     elsif D1 /= 0 then
                        Trunc := True;
                     end if;
                  end;
               end if;
               if Idx2 > Skip_Low then
                  declare
                     Dst : constant Natural := Idx2 - Skip_Low;
                  begin
                     if Dst <= Decode_Cap then
                        if D2 >= 0 then
                           Limbs (Dst) := D2;
                        else
                           Limbs (Dst) := 0;
                        end if;
                        if D2 > 0 and then Dst > Out_High then Out_High := Dst; end if;
                     elsif D2 > 0 then
                        Trunc := True;
                     end if;
                  end;
               end if;
            end;
         end loop;
         Total_Limbs := Highest;
         Len := Out_High;
      end;
   end Decode_Num_Val_Limbs;

   procedure Decode_Num_Val_Limbs
     (Node   : TREE;
      Limbs  : out Big_Limb_Arr;
      Len    : out Natural;
      Is_Neg : out Boolean;
      Trunc  : out Boolean)
   is
      Tot : Natural;
   begin
      Decode_Num_Val_Limbs (Node, Limbs, Len, Is_Neg, Trunc, 0, Tot);
      if Tot = 0 then
         null;
      end if;
   end Decode_Num_Val_Limbs;

   function Cmp_Big (A : Big_Limb_Arr; AL : Natural; B : Big_Limb_Arr; BL : Natural) return Integer is
   begin
      if AL < BL then return -1; end if;
      if AL > BL then return 1; end if;
      for I in reverse 1 .. AL loop
         if A (I) < B (I) then return -1; end if;
         if A (I) > B (I) then return 1; end if;
      end loop;
      return 0;
   end Cmp_Big;

   procedure Mul2_Big (A : in out Big_Limb_Arr; AL : in out Natural) is
      Carry : Natural := 0;
   begin
      for I in 1 .. AL loop
         declare
            T : constant Natural := A (I) * 2 + Carry;
         begin
            A (I) := T mod 10000;
            Carry := T / 10000;
         end;
      end loop;
      if Carry > 0 and then AL < Max_Big_Limbs then
         AL := AL + 1;
         A (AL) := Carry;
      end if;
   end Mul2_Big;

   procedure Sub_Big (A : in out Big_Limb_Arr; AL : in out Natural; B : Big_Limb_Arr; BL : Natural) is
      Borrow : Integer := 0;
   begin
      for I in 1 .. AL loop
         declare
            BV : Integer;
            D  : Integer;
         begin
            if I <= BL then
               BV := Integer (B (I));
            else
               BV := 0;
            end if;
            D := Integer (A (I)) - BV - Borrow;
            if D < 0 then
               D := D + 10000;
               Borrow := 1;
            else
               Borrow := 0;
            end if;
            A (I) := Natural (D);
         end;
      end loop;
      while AL > 1 and then A (AL) = 0 loop
         AL := AL - 1;
      end loop;
   end Sub_Big;

   procedure Div2_Big (A : in out Big_Limb_Arr; AL : in out Natural) is
      Rem_V : Natural := 0;
   begin
      for I in reverse 1 .. AL loop
         declare
            Cur : constant Natural := Rem_V * 10000 + A (I);
         begin
            A (I) := Cur / 2;
            Rem_V := Cur mod 2;
         end;
      end loop;
      while AL > 1 and then A (AL) = 0 loop
         AL := AL - 1;
      end loop;
   end Div2_Big;

   procedure Mul_Big
     (A       : Big_Limb_Arr;
      AL      : Natural;
      B       : Big_Limb_Arr;
      BL      : Natural;
      Out_Arr : out Big_Limb_Arr;
      Out_Len : out Natural;
      Trunc   : out Boolean)
   is
      Res_Arr : Big_Limb_Arr := (others => 0);
      Res_Len : Natural := 1;
   begin
      Out_Arr := Res_Arr;
      Out_Len := 1;
      Trunc   := False;
      if (AL = 1 and then A (1) = 0) or else (BL = 1 and then B (1) = 0) then
         return;
      end if;
      if AL + BL > Max_Big_Limbs - 4 then
         Trunc := True;
         return;
      end if;
      for I in 1 .. AL loop
         declare
            Carry : Long_Integer := 0;
            AI    : constant Long_Integer := Long_Integer (A (I));
         begin
            for J in 1 .. BL loop
               declare
                  K : constant Natural := I + J - 1;
                  S : constant Long_Integer := Long_Integer (Res_Arr (K)) + AI * Long_Integer (B (J)) + Carry;
               begin
                  Res_Arr (K) := Natural (S mod 10000);
                  Carry := S / 10000;
               end;
            end loop;
            if Carry > 0 then
               declare
                  K : Natural := I + BL;
               begin
                  while Carry > 0 and then K <= Max_Big_Limbs loop
                     declare
                        S : constant Long_Integer := Long_Integer (Res_Arr (K)) + Carry;
                     begin
                        Res_Arr (K) := Natural (S mod 10000);
                        Carry := S / 10000;
                        K := K + 1;
                     end;
                  end loop;
                  if Carry > 0 then
                     Out_Arr := Res_Arr;
                     Trunc := True;
                     return;
                  end if;
               end;
            end if;
         end;
      end loop;
      Res_Len := AL + BL;
      while Res_Len > 1 and then Res_Arr (Res_Len) = 0 loop
         Res_Len := Res_Len - 1;
      end loop;
      Out_Arr := Res_Arr;
      Out_Len := Res_Len;
   end Mul_Big;

   -- Exact arbitrary-precision rational (N / D, with sign Neg) rounded half-away-from-zero
   -- into signed [Min_I .. Max_I], with optional 64-bit positive 2^63 clamp for Ada 'Last ticks.
   procedure Eval_Big_Rational_To_I64_Checked
     (N_Init               : Big_Limb_Arr;
      N_Len0               : Natural;
      D_Init               : Big_Limb_Arr;
      D_Len0               : Natural;
      Neg                  : Boolean;
      Min_I                : Integer_64;
      Max_I                : Integer_64;
      Allow_Pos_2_63_Clamp : Boolean;
      Val                  : out Integer_64;
      Overflowed           : out Boolean;
      Round_Outward        : Boolean := False)
   is
      N_Cur  : Big_Limb_Arr := N_Init;
      N_Len  : Natural := N_Len0;
      D_Sh   : Big_Limb_Arr := D_Init;
      D_ShL  : Natural := D_Len0;
      Shift  : Natural := 0;
      Q      : Unsigned_64 := U64_Zero;
      Q_Ovf  : Boolean := False;
   begin
      Val := 0;
      Overflowed := False;
      if D_Len0 = 1 and then D_Init (1) = 0 then
         Overflowed := True;
         return;
      end if;
      if N_Len = 1 and then N_Cur (1) = 0 then
         return;
      end if;
      -- Shift D left until D_Sh > N_Cur (or Shift hits 64 -> quotient >= 2^64)
      while Cmp_Big (N_Cur, N_Len, D_Sh, D_ShL) >= 0 loop
         if Shift = 64 or else D_ShL >= Max_Big_Limbs - 2 then
            if Neg then
               Val := Min_I;
            else
               Val := Max_I;
            end if;
            Overflowed := True;
            return;
         end if;
         Mul2_Big (D_Sh, D_ShL);
         Shift := Shift + 1;
      end loop;
      for Step in 1 .. Shift loop
         Div2_Big (D_Sh, D_ShL);
         Q := Shift_Left (Q, 1);
         if Cmp_Big (N_Cur, N_Len, D_Sh, D_ShL) >= 0 then
            Sub_Big (N_Cur, N_Len, D_Sh, D_ShL);
            Q := Bit_Or (Q, U64_One);
         end if;
      end loop;
      -- Round: outward (ceiling of magnitude for 'Mantissa/'Large) or half-away-from-zero (2 * Remainder >= D)
      if Round_Outward then
         if not (N_Len = 1 and then N_Cur (1) = 0) then
            if Q = U64_Last then
               Q_Ovf := True;
            else
               Q := Q + U64_One;
            end if;
         end if;
      else
         Mul2_Big (N_Cur, N_Len);
         if Cmp_Big (N_Cur, N_Len, D_Init, D_Len0) >= 0 then
            if Q = U64_Last then
               Q_Ovf := True;
            else
               Q := Q + U64_One;
            end if;
         end if;
      end if;
      if Q_Ovf then
         if Neg then
            Val := Min_I;
         else
            Val := Max_I;
         end if;
         Overflowed := True;
         return;
      end if;
      if not Neg then
         if Allow_Pos_2_63_Clamp and then Max_I = Integer_64'Last
           and then Q = U64_Sign_Bit
         then
            Val := Max_I;
         elsif Max_I < 0 or else Q > To_U64 (Max_I) then
            Val := Max_I;
            Overflowed := True;
         else
            Val := To_I64 (Q);
         end if;
      else
         declare
            Max_Neg : Unsigned_64;
         begin
            if Min_I = Integer_64'First then
               Max_Neg := U64_Sign_Bit;
            elsif Min_I < 0 then
               Max_Neg := To_U64 (-Min_I);
            else
               Max_Neg := U64_Zero;
            end if;
            if Q > Max_Neg then
               Val := Min_I;
               Overflowed := True;
            elsif Q = U64_Sign_Bit then
               Val := Integer_64'First;
            else
               Val := -To_I64 (Q);
            end if;
         end;
      end if;
   end Eval_Big_Rational_To_I64_Checked;

   function Eval_Rational_To_F64
     (N_Init : Big_Limb_Arr;
      N_Len0 : Natural;
      D_Init : Big_Limb_Arr;
      D_Len0 : Natural;
      Neg    : Boolean) return IEEE_Float_64
   is
      N_Digs     : Big_Limb_Arr := N_Init;
      D_Digs     : Big_Limb_Arr := D_Init;
      N_Len      : Natural := N_Len0;
      D_Len      : Natural := D_Len0;
      Exp        : Integer := 0;
      Bits       : Integer;
      Biased_Exp : Integer;
      Q          : Unsigned_64 := U64_Zero;
      Mant_Bits  : Unsigned_64 := U64_Zero;
      C          : Integer;
      Bits64     : Unsigned_64;
   begin
      if (N_Len = 1 and then N_Digs (1) = 0) or else (D_Len = 1 and then D_Digs (1) = 0) then
         return 0.0;
      end if;
      -- Normalize so D <= N < 2*D, with true value = (N / D) * 2^Exp
      if Cmp_Big (N_Digs, N_Len, D_Digs, D_Len) < 0 then
         while Cmp_Big (N_Digs, N_Len, D_Digs, D_Len) < 0 and then Exp > -1100 loop
            Mul2_Big (N_Digs, N_Len);
            Exp := Exp - 1;
         end loop;
      else
         while Cmp_Big (N_Digs, N_Len, D_Digs, D_Len) >= 0 and then Exp < 1030 loop
            Mul2_Big (D_Digs, D_Len);
            Exp := Exp + 1;
         end loop;
         Mul2_Big (N_Digs, N_Len);
         Exp := Exp - 1;
      end if;
      if Exp >= 1024 then
         if Neg then
            Bits64 := U64_Neg_Inf;
         else
            Bits64 := U64_Pos_Inf;
         end if;
         return U64_To_F64 (Bits64);
      elsif Exp < -1075 then
         return 0.0;
      end if;
      if Exp >= -1022 then
         Bits := 53;
         Biased_Exp := Exp + 1023;
      else
         Bits := 53 - (-1022 - Exp);
         Biased_Exp := 0;
      end if;
      if Bits = 0 then
         -- Exp = -1075: value is (N / D) * 0.5 * 2^-1074 with D <= N < 2*D;
         -- exact tie (N = D) rounds to even (0), strictly greater (N > D) rounds up to 1.
         if Cmp_Big (N_Digs, N_Len, D_Digs, D_Len) > 0 then
            Q := U64_One;
         end if;
      else
         for B in 1 .. Bits loop
            Q := Shift_Left (Q, 1);
            if Cmp_Big (N_Digs, N_Len, D_Digs, D_Len) >= 0 then
               Sub_Big (N_Digs, N_Len, D_Digs, D_Len);
               Q := Bit_Or (Q, U64_One);
            end if;
            if B < Bits then
               Mul2_Big (N_Digs, N_Len);
            end if;
         end loop;
         -- Round to nearest-even using remainder N / D
         Mul2_Big (N_Digs, N_Len);
         C := Cmp_Big (N_Digs, N_Len, D_Digs, D_Len);
         if C > 0 or else (C = 0 and then Bit_And (Q, U64_One) = U64_One) then
            Q := Q + U64_One;
         end if;
      end if;
      if Biased_Exp > 0 then
         if Q >= U64_Two_53 then
            Q := Shift_Right (Q, 1);
            Biased_Exp := Biased_Exp + 1;
         end if;
         if Biased_Exp >= 2047 then
            if Neg then
               Bits64 := U64_Neg_Inf;
            else
               Bits64 := U64_Pos_Inf;
            end if;
            return U64_To_F64 (Bits64);
         end if;
         Mant_Bits := Bit_And (Q, U64_Mant_Mask);
      else
         if Q >= U64_Two_52 then
            Biased_Exp := 1;
            Mant_Bits := Bit_And (Q, U64_Mant_Mask);
         else
            Mant_Bits := Q;
         end if;
      end if;
      if Neg then
         Bits64 := U64_Sign_Bit;
      else
         Bits64 := U64_Zero;
      end if;
      Bits64 := Bit_Or (Bit_Or (Bits64, Shift_Left (To_U64 (Long_Integer (Biased_Exp)), 52)), Mant_Bits);
      return U64_To_F64 (Bits64);
   end Eval_Rational_To_F64;

   function Tree_Key (T : TREE) return Unsigned_32 is
      Pg : constant Unsigned_32 := Short_To_U16 (T.TPG);
      Ty : constant Unsigned_32 := Unsigned_32 (T.TTY);
      Ln : constant Unsigned_32 := Unsigned_32 (T.TLN);
   begin
      return Pg * 65_536 + Ty * 256 + Ln;
   end Tree_Key;

   function Tree_Key_Str (T : TREE) return String is
      K : constant String := Unsigned_32'Image (Tree_Key (T));
   begin
      if K (K'First) = ' ' then
         return K (K'First + 1 .. K'Last);
      end if;
      return K;
   end Tree_Key_Str;

   function Is_Void_Tree (T : TREE) return Boolean is
   begin
      return T = CONST_VOID or else T = CONST_NIL or else T = CONST_VIRGIN
        or else KIND (T) = DN_VOID or else KIND (T) = DN_NIL;
   end Is_Void_Tree;

   function Sym_Name (T : TREE) return String is
   begin
      if Is_Void_Tree (T) then
         return "";
      end if;
      if KIND (T) = DN_SYMBOL_REP or else KIND (T) = DN_TXTREP then
         return PRINTNAME (T);
      end if;
      if KIND (T) not in CLASS_DEF_NAME and then KIND (T) not in CLASS_DESIGNATOR and then KIND (T) /= DN_STRING_LITERAL then
         return "";
      end if;
      declare
         S : constant TREE := D (LX_SYMREP, T);
      begin
         if Is_Void_Tree (S) then
            return "";
         end if;
         return PRINTNAME (S);
      end;
   end Sym_Name;

   function Lower_Name (S : String) return String is
   begin
      return A83_Strings.To_Lower (S);
   end Lower_Name;

   function Sanitize_Ident (S : String) return String is
   begin
      return Ada_Sym_Util.Sanitize_Ada_Ident (S);
   end Sanitize_Ident;

   function Get_Name_Defn (Name_Node : TREE) return TREE is
      Cur : TREE := Name_Node;
   begin
      while not Is_Void_Tree (Cur) and then KIND (Cur) = DN_SELECTED loop
         Cur := D (AS_DESIGNATOR, Cur);
      end loop;
      if Is_Void_Tree (Cur) then
         return CONST_VOID;
      end if;
      if KIND (Cur) in CLASS_DESIGNATOR then
         return D (SM_DEFN, Cur);
      end if;
      return Cur;
   end Get_Name_Defn;

   function Canonical_Def (Id : TREE) return TREE is
   begin
      if Is_Void_Tree (Id) then
         return CONST_VOID;
      end if;
      case KIND (Id) is
         when DN_PROCEDURE_ID | DN_FUNCTION_ID | DN_OPERATOR_ID
            | DN_PACKAGE_ID | DN_GENERIC_ID
            | DN_IN_ID | DN_OUT_ID | DN_IN_OUT_ID
            | DN_TYPE_ID | DN_CONSTANT_ID | DN_DISCRIMINANT_ID =>
            declare
               F : constant TREE := D (SM_FIRST, Id);
            begin
               if not Is_Void_Tree (F) then
                  return F;
               end if;
            end;
         when others =>
            null;
      end case;
      return Id;
   end Canonical_Def;

   function Canonical_Exc (Exc_Id : TREE) return TREE is
      Cur : TREE := Exc_Id;
   begin
      for Step in 1 .. 1024 loop
         exit when Is_Void_Tree (Cur) or else KIND (Cur) /= DN_EXCEPTION_ID;
         declare
            Def : constant TREE := Get_Name_Defn (D (SM_RENAMES_EXC, Cur));
         begin
            exit when Is_Void_Tree (Def) or else KIND (Def) /= DN_EXCEPTION_ID;
            Cur := Def;
         end;
      end loop;
      return Cur;
   end Canonical_Exc;

   function Resolve_Type_Spec (T : TREE) return TREE is
      Cur : TREE := T;
   begin
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         case KIND (Cur) is
            when DN_PRIVATE | DN_L_PRIVATE =>
               declare
                  Full : constant TREE := D (SM_TYPE_SPEC, Cur);
                  Der  : constant TREE := D (SM_DERIVED, Cur);
               begin
                  if not Is_Void_Tree (Full) then
                     Cur := Full;
                  elsif not Is_Void_Tree (Der) then
                     Cur := Der;
                  else
                     exit;
                  end if;
               end;
            when DN_INCOMPLETE =>
               declare
                  XFull : constant TREE := D (XD_FULL_TYPE_SPEC, Cur);
               begin
                  if not Is_Void_Tree (XFull) then
                     Cur := XFull;
                  else
                     exit;
                  end if;
               end;
            when others =>
               exit;
         end case;
      end loop;
      return Cur;
   end Resolve_Type_Spec;

   function Base_Type_Spec (T : TREE) return TREE is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return CONST_VOID;
      end if;
      if KIND (R) in CLASS_NON_TASK then
         declare
            B : constant TREE := D (SM_BASE_TYPE, R);
         begin
            if not Is_Void_Tree (B) then
               return Resolve_Type_Spec (B);
            end if;
         end;
      end if;
      return R;
   end Base_Type_Spec;

   function Safe_SM_Value (Node : TREE) return TREE is
   begin
      if Is_Void_Tree (Node) then
         return CONST_VOID;
      end if;
      case KIND (Node) is
         when DN_USED_CHAR | DN_USED_OBJECT_ID
            | DN_ATTRIBUTE | DN_SELECTED
            | DN_NUMERIC_LITERAL | DN_NULL_ACCESS
            | DN_FUNCTION_CALL
            | DN_CONVERSION | DN_QUALIFIED | DN_PARENTHESIZED
            | DN_SHORT_CIRCUIT | DN_RANGE_MEMBERSHIP | DN_TYPE_MEMBERSHIP =>
            return D (SM_VALUE, Node);
         when others =>
            return CONST_VOID;
      end case;
   end Safe_SM_Value;

   function Has_Static_Val (T : TREE) return Boolean is
   begin
      if Is_Void_Tree (T) then
         return False;
      end if;
      return KIND (T) = DN_NUM_VAL or else KIND (T) = DN_REAL_VAL;
   end Has_Static_Val;

   procedure Limbs_To_I64_Checked
     (Digs       : Big_Limb_Arr;
      Ndig       : Natural;
      Neg        : Boolean;
      Trunc      : Boolean;
      Val        : out Integer_64;
      Overflowed : out Boolean)
   is
      -- U64_Last = 1_844_674_407_370_955 * 10_000 + 1_615
      Lim_Hi : constant Unsigned_64 := U64_From_Halves (429_496, 3_133_608_139);
      Lim_Lo : constant Unsigned_64 := U64_From_Halves (429_496, 3_133_608_138);
      Acc    : Unsigned_64 := U64_Zero;
      Ovf    : Boolean := Trunc;
   begin
      Overflowed := False;
      for I in reverse 1 .. Ndig loop
         declare
            D_I : constant Integer := Digs (I);
            D_U : constant Unsigned_64 := To_U64 (Long_Integer (D_I));
            Lim : Unsigned_64;
         begin
            if D_I <= 1_615 then
               Lim := Lim_Hi;
            else
               Lim := Lim_Lo;
            end if;
            if Acc > Lim then
               Ovf := True;
               Acc := U64_Last;
            else
               Acc := Acc * U64_10000 + D_U;
            end if;
         end;
      end loop;
      if Neg then
         if Ovf or else Acc > U64_Sign_Bit then
            Val := Integer_64'First;
            Overflowed := True;
         elsif Acc = U64_Sign_Bit then
            Val := Integer_64'First;
         else
            Val := -To_I64 (Acc);
         end if;
      else
         if Ovf or else Acc >= U64_Sign_Bit then
            Val := Integer_64'Last;
            Overflowed := True;
         else
            Val := To_I64 (Acc);
         end if;
      end if;
   end Limbs_To_I64_Checked;

   procedure Round_F64_To_I64_Checked
     (V                    : A83_Bits.IEEE_Float_64;
      Val                  : out Integer_64;
      Valid                : out Boolean;
      Min_I                : Integer_64 := Integer_64'First;
      Max_I                : Integer_64 := Integer_64'Last;
      Allow_Pos_2_63_Clamp : Boolean := False;
      Round_Outward        : Boolean := False)
   is
      Min_F : constant IEEE_Float_64 := IEEE_Float_64 (Min_I);
      Max_F : constant IEEE_Float_64 := IEEE_Float_64 (Max_I);
      Rnd   : IEEE_Float_64;
      R     : Integer_64 := 0;
   begin
      Val   := 0;
      Valid := True;
      if not (V = V) then
         Valid := False;
         return;
      end if;
      if Round_Outward then
         if V >= 0.0 then
            Rnd := F64_Ceiling (V);
         else
            Rnd := F64_Floor (V);
         end if;
      else
         Rnd := F64_Rounding (V);
      end if;
      -- IEEE_Float_64(Integer_64'Last) = 2.0**63 = 9223372036854775808.0 which is > Integer_64'Last!
      if Rnd < Min_F then
         Val   := Min_I;
         Valid := False;
      elsif Rnd >= 9223372036854775808.0 then
         Val := Max_I;
         if not (Allow_Pos_2_63_Clamp and then Max_I = Integer_64'Last
                 and then Rnd = 9223372036854775808.0)
         then
            Valid := False;
         end if;
      elsif Max_I < Integer_64'Last and then Rnd > Max_F then
         Val   := Max_I;
         Valid := False;
      elsif Rnd <= -9223372036854775808.0 then
         Val := Min_I;
      else
         R := Integer_64 (Rnd);
         if R < Min_I then
            Val   := Min_I;
            Valid := False;
         elsif R > Max_I then
            Val   := Max_I;
            Valid := False;
         else
            Val := R;
         end if;
      end if;
   end Round_F64_To_I64_Checked;

   procedure Eval_Int64_Checked
     (Val_Node   : TREE;
      Val        : out Integer_64;
      Overflowed : out Boolean)
   is
   begin
      Val := 0;
      Overflowed := False;
      if Is_Void_Tree (Val_Node) then
         return;
      end if;
      if KIND (Val_Node) = DN_REAL_VAL then
         -- Exact arbitrary-precision rational evaluation (falling back to f64 only if >2000-digit truncated)
         declare
            NNode : constant TREE := D (XD_NUMER, Val_Node);
            DNode : constant TREE := D (XD_DENOM, Val_Node);
         begin
            if not Is_Void_Tree (DNode) and then KIND (DNode) = DN_NUM_VAL
              and then DNode.TLN = 0 and then DNode.TPG = 1
            then
               Eval_Int64_Checked (NNode, Val, Overflowed);
               return;
            end if;
            declare
               N_Digs, D_Digs : Big_Limb_Arr;
               N_Len, D_Len   : Natural;
               N_Neg, D_Neg   : Boolean;
               N_Tr, D_Tr     : Boolean;
            begin
               Decode_Num_Val_Limbs (NNode, N_Digs, N_Len, N_Neg, N_Tr);
               Decode_Num_Val_Limbs (DNode, D_Digs, D_Len, D_Neg, D_Tr);
               if not N_Tr and then not D_Tr then
                  Eval_Big_Rational_To_I64_Checked
                    (N_Digs, N_Len, D_Digs, D_Len, N_Neg xor D_Neg,
                     Integer_64'First, Integer_64'Last, False, Val, Overflowed);
                  return;
               end if;
            end;
            declare
               Ok : Boolean;
            begin
               Round_F64_To_I64_Checked (Eval_Float64 (Val_Node), Val, Ok);
               Overflowed := not Ok;
            end;
         end;
         return;
      end if;
      if KIND (Val_Node) /= DN_NUM_VAL then
         return;
      end if;
      if Val_Node.TLN = 0 then
         Val := Integer_64 (Val_Node.TPG);
         return;
      end if;
      declare
         Digs  : Big_Limb_Arr;
         Ndig  : Natural;
         Neg   : Boolean;
         Trunc : Boolean;
      begin
         Decode_Num_Val_Limbs (Val_Node, Digs, Ndig, Neg, Trunc);
         Limbs_To_I64_Checked (Digs, Ndig, Neg, Trunc, Val, Overflowed);
      end;
   end Eval_Int64_Checked;

   function Eval_Int64 (Val_Node : TREE) return Integer_64 is
      V   : Integer_64;
      Ovf : Boolean;
   begin
      Eval_Int64_Checked (Val_Node, V, Ovf);
      if Ovf then
         null;
      end if;
      return V;
   end Eval_Int64;

   function Eval_Float64 (Val_Node : TREE) return IEEE_Float_64 is
   begin
      if Is_Void_Tree (Val_Node) then
         return 0.0;
      end if;
      if KIND (Val_Node) = DN_NUM_VAL then
         declare
            N_Digs : Big_Limb_Arr;
            D_Digs : Big_Limb_Arr := (others => 0);
            N_Len  : Natural;
            N_Neg  : Boolean;
            Trunc  : Boolean;
         begin
            D_Digs (1) := 1;
            Decode_Num_Val_Limbs (Val_Node, N_Digs, N_Len, N_Neg, Trunc);
            if Trunc then
               if N_Neg then
                  return U64_To_F64 (U64_Neg_Inf);
               else
                  return U64_To_F64 (U64_Pos_Inf);
               end if;
            end if;
            return Eval_Rational_To_F64 (N_Digs, N_Len, D_Digs, 1, N_Neg);
         end;
      end if;
      if KIND (Val_Node) = DN_REAL_VAL then
         declare
            NNode  : constant TREE := D (XD_NUMER, Val_Node);
            DNode  : constant TREE := D (XD_DENOM, Val_Node);
            N_Digs, D_Digs : Big_Limb_Arr;
            N_Len, D_Len   : Natural;
            N_Tot, D_Tot   : Natural;
            N_Neg, D_Neg   : Boolean;
            N_Tr, D_Tr     : Boolean;
            Neg            : Boolean;
         begin
            Decode_Num_Val_Limbs (NNode, N_Digs, N_Len, N_Neg, N_Tr, 0, N_Tot);
            Decode_Num_Val_Limbs (DNode, D_Digs, D_Len, D_Neg, D_Tr, 0, D_Tot);
            Neg := N_Neg xor D_Neg;
            if N_Tr or else D_Tr then
               -- Base-10000: 90 limbs = 360 decimal digits, strictly exceeding IEEE-754 f64 exponent range
               if N_Tot > D_Tot + 90 then
                  if Neg then
                     return U64_To_F64 (U64_Neg_Inf);
                  else
                     return U64_To_F64 (U64_Pos_Inf);
                  end if;
               elsif D_Tot > N_Tot + 90 then
                  if Neg then
                     return U64_To_F64 (U64_Sign_Bit);
                  else
                     return U64_To_F64 (U64_Zero);
                  end if;
               else
                  declare
                     Max_Tot : constant Natural := Max_Nat (N_Tot, D_Tot);
                     Skip    : Natural := 0;
                  begin
                     if Max_Tot > 400 then
                        Skip := Max_Tot - 400;
                     end if;
                     Decode_Num_Val_Limbs (NNode, N_Digs, N_Len, N_Neg, N_Tr, Skip, N_Tot);
                     Decode_Num_Val_Limbs (DNode, D_Digs, D_Len, D_Neg, D_Tr, Skip, D_Tot);
                  end;
               end if;
            end if;
            return Eval_Rational_To_F64 (N_Digs, N_Len, D_Digs, D_Len, Neg);
         end;
      end if;
      return 0.0;
   end Eval_Float64;

   function Format_Float64 (V : IEEE_Float_64) return String is
      Bits : constant Unsigned_64 := F64_To_U64 (V);
      Exp  : constant Unsigned_64 := Bit_And (Shift_Right (Bits, 52), U64_Exp_Mask);
      Frac : constant Unsigned_64 := Bit_And (Bits, U64_Mant_Mask);
      Neg  : constant Boolean := Bit_And (Shift_Right (Bits, 63), U64_One) /= U64_Zero;
   begin
      if Exp = U64_Exp_Mask then
         if Frac /= U64_Zero then
            return "nan";
         elsif Neg then
            return "-inf";
         else
            return "inf";
         end if;
      end if;
      -- Print full 17 significant digits (Aft => 16) for exact IEEE-754 f64 round-trip!
      declare
         Buf : String (1 .. 64);
      begin
         Long_Float_IO.Put (Buf, Long_Float (V), Aft => 16, Exp => 3);
         return A83_Strings.Trim (Buf);
      exception
         when others =>
            return "0.0";
      end;
   end Format_Float64;

   function Is_Standard_Root_Enum (T : TREE; Name : String) return Boolean is
      B   : TREE := Base_Type_Spec (T);
      Src : TREE;
   begin
      if Is_Void_Tree (B) or else KIND (B) /= DN_ENUMERATION then
         return False;
      end if;
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (B) or else KIND (B) /= DN_ENUMERATION;
         declare
            Der : constant TREE := D (SM_DERIVED, B);
         begin
            exit when Is_Void_Tree (Der);
            B := Base_Type_Spec (Der);
         end;
      end loop;
      if Is_Void_Tree (B) or else KIND (B) /= DN_ENUMERATION then
         return False;
      end if;
      Src := D (XD_SOURCE_NAME, B);
      if Is_Void_Tree (Src) or else Sym_Name (Src) /= Name then
         return False;
      end if;
      return Is_Predefined_Standard_Pkg (D (XD_REGION, Src));
   end Is_Standard_Root_Enum;

   function Is_Boolean_Type (T : TREE) return Boolean is
   begin
      return Is_Standard_Root_Enum (T, "BOOLEAN");
   end Is_Boolean_Type;

   function Is_Character_Type (T : TREE) return Boolean is
   begin
      return Is_Standard_Root_Enum (T, "CHARACTER");
   end Is_Character_Type;

   function Is_Discrete_Type (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      return KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION
        or else KIND (R) = DN_UNIVERSAL_INTEGER or else KIND (R) = DN_ANY_INTEGER;
   end Is_Discrete_Type;

   function Is_Integer_Type (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      return KIND (R) = DN_INTEGER or else KIND (R) = DN_UNIVERSAL_INTEGER
        or else KIND (R) = DN_ANY_INTEGER;
   end Is_Integer_Type;

   function Is_Float_Type (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      return KIND (R) = DN_FLOAT or else KIND (R) = DN_UNIVERSAL_REAL
        or else KIND (R) = DN_ANY_REAL;
   end Is_Float_Type;

   function Is_Fixed_Type (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      return KIND (R) = DN_FIXED or else KIND (R) = DN_UNIVERSAL_FIXED;
   end Is_Fixed_Type;

   function Is_Access_Type (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      return KIND (R) = DN_ACCESS or else KIND (R) = DN_CONSTRAINED_ACCESS;
   end Is_Access_Type;

   function Is_Scalar_Type (T : TREE) return Boolean is
   begin
      return Is_Discrete_Type (T) or else Is_Float_Type (T)
        or else Is_Fixed_Type (T) or else Is_Access_Type (T);
   end Is_Scalar_Type;

   function Is_Record_Type (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      return KIND (R) = DN_RECORD or else KIND (R) = DN_CONSTRAINED_RECORD;
   end Is_Record_Type;

   function Is_Task_Type (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      return KIND (R) = DN_TASK_SPEC;
   end Is_Task_Type;

   function Is_Constrained_Array (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      return not Is_Void_Tree (R) and then KIND (R) = DN_CONSTRAINED_ARRAY;
   end Is_Constrained_Array;

   function Is_Unconstrained_Array (T : TREE) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      return not Is_Void_Tree (R) and then KIND (R) = DN_ARRAY;
   end Is_Unconstrained_Array;

   function Is_Array_Type (T : TREE) return Boolean is
   begin
      return Is_Constrained_Array (T) or else Is_Unconstrained_Array (T);
   end Is_Array_Type;

   function Is_String_Type (T : TREE) return Boolean is
      B : constant TREE := Base_Type_Spec (T);
   begin
      if Is_Void_Tree (B) or else KIND (B) /= DN_ARRAY then
         return False;
      end if;
      declare
         Idx_S : constant TREE := D (SM_INDEX_S, B);
         IL    : SEQ_TYPE;
         Dim   : Natural := 0;
         Tmp   : TREE;
      begin
         if Is_Void_Tree (Idx_S) then
            return False;
         end if;
         IL := LIST (Idx_S);
         while not IS_EMPTY (IL) loop
            POP (IL, Tmp);
            Dim := Dim + 1;
            if Dim > 1 then
               return False;
            end if;
         end loop;
         if Dim /= 1 then
            return False;
         end if;
      end;
      return Is_Character_Type (D (SM_COMP_TYPE, B));
   end Is_String_Type;

   function Safe_Impl_Size (T : TREE) return Integer_64 is
      N : TREE;
      V : Integer_64;
      O : Boolean;
   begin
      if Is_Void_Tree (T) then
         return 0;
      end if;
      N := D (CD_IMPL_SIZE, T);
      if Is_Void_Tree (N) then
         return 0;
      end if;
      if KIND (N) = DN_NUM_VAL then
         Eval_Int64_Checked (N, V, O);
         if O or else V < 0 then
            return 0;
         end if;
         return V;
      end if;
      return 0;
   end Safe_Impl_Size;

   -- Effective static bounds for integer representation sizing:
   -- Dynamic or null subtypes of a named type inherit its first-named subtype's bounds
   -- so Dyn_U8 / Null_U8 match U8's storage width, while U8'Base (R = B) keeps base bounds!
   procedure Get_Effective_Integer_Bounds
     (R, B   : TREE;
      Static : out Boolean;
      Lo, Hi : out Integer_64)
   is
      Res_St : Boolean;
      Res_Lo : Integer_64;
      Res_Hi : Integer_64;
   begin
      Get_Discrete_Bounds (R, Res_St, Res_Lo, Res_Hi);
      if (not Res_St or else Res_Lo > Res_Hi) and then not Is_Void_Tree (B) and then R /= B then
         if KIND (B) in CLASS_NON_TASK then
            declare
               SN : constant TREE := D (XD_SOURCE_NAME, B);
            begin
               if not Is_Void_Tree (SN) and then KIND (SN) in CLASS_TYPE_NAME then
                  declare
                     FN : constant TREE := Resolve_Type_Spec (D (SM_TYPE_SPEC, SN));
                     FSt : Boolean := False;
                     FLo, FHi : Integer_64 := 0;
                  begin
                     if not Is_Void_Tree (FN) and then FN /= R then
                        Get_Discrete_Bounds (FN, FSt, FLo, FHi);
                        if FSt and then FLo <= FHi then
                           Static := True;
                           Lo := FLo;
                           Hi := FHi;
                           return;
                        end if;
                     end if;
                  end;
               end if;
            end;
         end if;
      end if;
      if (not Res_St or else Res_Lo > Res_Hi) and then not Is_Void_Tree (B) then
         declare
            BSt : Boolean := False;
            BLo, BHi : Integer_64 := 0;
         begin
            Get_Discrete_Bounds (B, BSt, BLo, BHi);
            if BSt then
               Res_St := True;
               Res_Lo := BLo;
               Res_Hi := BHi;
            end if;
         end;
      end if;
      Static := Res_St;
      Lo     := Res_Lo;
      Hi     := Res_Hi;
   end Get_Effective_Integer_Bounds;

   function Min_Bits_For_Range (Lo, Hi : Integer_64) return Natural is
      Min_V : constant Integer_64 := Min_I64 (Lo, Hi);
      Max_V : constant Integer_64 := Max_I64 (Lo, Hi);
   begin
      if (Min_V >= 0 and then Max_V <= 255)
        or else (Min_V >= -128 and then Max_V <= 127)
      then
         return 8;
      elsif (Min_V >= 0 and then Max_V <= 65535)
        or else (Min_V >= -32768 and then Max_V <= 32767)
      then
         return 16;
      elsif (Min_V >= 0 and then Max_V <= 4294967295)
        or else (Min_V >= -2147483648 and then Max_V <= 2147483647)
      then
         return 32;
      else
         return 64;
      end if;
   end Min_Bits_For_Range;

   function Query_Enum_Rep
     (T      : TREE;
      Lo_Pos : Integer_64 := Integer_64'First;
      Hi_Pos : Integer_64 := Integer_64'Last) return Enum_Rep_Info
   is
      Res : Enum_Rep_Info;
      Cur : TREE := Base_Type_Spec (T);
   begin
      Res.Rep_Type := CONST_VOID;
      if Is_Void_Tree (Cur) then
         Cur := Resolve_Type_Spec (T);
      end if;
      for Step in 1 .. 16 loop
         exit when Is_Void_Tree (Cur) or else KIND (Cur) /= DN_ENUMERATION;
         declare
            LS : constant TREE := D (SM_LITERAL_S, Cur);
         begin
            if not Is_Void_Tree (LS) then
               declare
                  EL        : SEQ_TYPE := LIST (LS);
                  Lit       : TREE;
                  Any_Rep   : Boolean := False;
                  Non_Ident : Boolean := False;
                  Has_Neg   : Boolean := False;
                  Has_Rng   : Boolean := False;
                  Min_R     : Integer_64 := Integer_64'Last;
                  Max_R     : Integer_64 := Integer_64'First;
               begin
                  while not IS_EMPTY (EL) loop
                     POP (EL, Lit);
                     declare
                        Pos : constant Integer_64 := Integer_64 (DI (SM_POS, Lit));
                        RV  : constant TREE := D (SM_REP, Lit);
                        V   : Integer_64 := Pos;
                     begin
                        if Has_Static_Val (RV) then
                           Any_Rep := True;
                           V := Eval_Int64 (RV);
                           if V /= Pos then
                              Non_Ident := True;
                           end if;
                           if V < 0 then
                              Has_Neg := True;
                           end if;
                        end if;
                        if Pos >= Lo_Pos and then Pos <= Hi_Pos then
                           if not Has_Rng then
                              Min_R := V; Max_R := V; Has_Rng := True;
                           else
                              if V < Min_R then Min_R := V; end if;
                              if V > Max_R then Max_R := V; end if;
                           end if;
                        end if;
                     end;
                  end loop;
                  if Any_Rep then
                     Res.Has_Any   := True;
                     Res.Has_Own   := (Step = 1);
                     Res.Non_Ident := Non_Ident;
                     Res.Has_Neg   := Has_Neg;
                     Res.Has_Range := Has_Rng;
                     Res.Min_Rep   := Min_R;
                     Res.Max_Rep   := Max_R;
                     if Non_Ident then
                        Res.Rep_Type := Cur;
                     end if;
                     return Res;
                  end if;
               end;
            end if;
         end;
         declare
            Next_E : constant TREE := Base_Type_Spec (D (SM_DERIVED, Cur));
         begin
            exit when Is_Void_Tree (Next_E) or else Next_E = Cur;
            Cur := Next_E;
         end;
      end loop;
      return Res;
   end Query_Enum_Rep;

   function Scalar_Bits (T : TREE) return Natural is
      R : constant TREE := Resolve_Type_Spec (T);
      B : constant TREE := Base_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return 32;
      end if;
      case KIND (R) is
         when DN_ACCESS | DN_CONSTRAINED_ACCESS =>
            return 64;
         when DN_UNIVERSAL_INTEGER | DN_ANY_INTEGER =>
            return 64;
         when DN_UNIVERSAL_REAL | DN_ANY_REAL | DN_UNIVERSAL_FIXED =>
            return 64;
         when DN_ENUMERATION =>
            declare
               Sz     : Integer_64 := Safe_Impl_Size (R);
               ERI    : constant Enum_Rep_Info := Query_Enum_Rep (R);
               Need_B : Natural := 8;
               Sz_B   : Natural;
            begin
               if Sz = 0 and then not Is_Void_Tree (B) and then KIND (B) = DN_ENUMERATION then
                  Sz := Safe_Impl_Size (B);
               end if;
               if ERI.Has_Any and then ERI.Has_Range then
                  Need_B := Min_Bits_For_Range (ERI.Min_Rep, ERI.Max_Rep);
               end if;
               -- Derived enum overriding a wide parent SM_REP back to narrow codes (A83-11-09):
               -- ignore stale inherited parent CD_IMPL_SIZE when no distinct 'Size clause was specified.
               if ERI.Has_Own and then not Is_Void_Tree (B) and then KIND (B) = DN_ENUMERATION
                 and then not Is_Void_Tree (D (SM_DERIVED, B))
               then
                  declare
                     Par_B : constant TREE := Base_Type_Spec (D (SM_DERIVED, B));
                  begin
                     if not Is_Void_Tree (Par_B) and then KIND (Par_B) = DN_ENUMERATION
                       and then Safe_Impl_Size (Par_B) = Sz and then Integer_64 (Need_B) < Sz
                     then
                        return Need_B;
                     end if;
                  end;
               end if;
               if Sz <= 8 then
                  Sz_B := 8;
               elsif Sz <= 16 then
                  Sz_B := 16;
               elsif Sz <= 32 then
                  Sz_B := 32;
               else
                  Sz_B := 64;
               end if;
               return Max_Nat (Sz_B, Need_B);
            end;
         when DN_INTEGER =>
            declare
               Sz : Integer_64 := Safe_Impl_Size (R);
               St : Boolean;
               Lo, Hi : Integer_64;
               Min_V, Max_V : Integer_64 := 0;
               Sz_B : Natural;
               Fits_Sz : Boolean := True;
            begin
               if Sz = 0 and then not Is_Void_Tree (B) and then KIND (B) = DN_INTEGER then
                  Sz := Safe_Impl_Size (B);
               end if;
               Get_Effective_Integer_Bounds (R, B, St, Lo, Hi);
               if St then
                  Min_V := Min_I64 (Lo, Hi);
                  Max_V := Max_I64 (Lo, Hi);
               end if;
               if Sz <= 8 then
                  Sz_B := 8;
               elsif Sz <= 16 then
                  Sz_B := 16;
               elsif Sz <= 32 then
                  Sz_B := 32;
               else
                  Sz_B := 64;
               end if;
               if Sz > 0 and then St then
                  Fits_Sz := Min_Bits_For_Range (Min_V, Max_V) <= Sz_B;
               end if;
               if Sz <= 0 or else not Fits_Sz then
                  if St then
                     if Min_V >= -32768 and then Max_V <= 32767 then return 16;
                     elsif Min_V >= -2147483648 and then Max_V <= 2147483647 then return 32;
                     else return 64;
                     end if;
                  end if;
                  return 32;
               end if;
               return Sz_B;
            end;
         when DN_FLOAT =>
            declare
               Sz : Integer_64 := Safe_Impl_Size (R);
            begin
               if Sz = 0 and then not Is_Void_Tree (B) and then KIND (B) = DN_FLOAT then
                  Sz := Safe_Impl_Size (B);
               end if;
               if Sz > 0 then
                  if Sz <= 32 then return 32; else return 64; end if;
               end if;
               declare
                  Acc : constant TREE := D (SM_ACCURACY, R);
               begin
                  if Has_Static_Val (Acc) and then Eval_Int64 (Acc) <= 6 then
                     return 32;
                  end if;
               end;
               return 64;
            end;
         when DN_FIXED =>
            declare
               Sz     : Integer_64 := Safe_Impl_Size (R);
               Sz_B   : Natural := 64;
               Need_B : Natural := 8;
               Rng    : TREE := D (SM_RANGE, R);
            begin
               if Sz = 0 and then not Is_Void_Tree (B) and then KIND (B) = DN_FIXED then
                  Sz := Safe_Impl_Size (B);
               end if;
               if Sz > 0 then
                  if Sz <= 8 then
                     Sz_B := 8;
                  elsif Sz <= 16 then
                     Sz_B := 16;
                  elsif Sz <= 32 then
                     Sz_B := 32;
                  else
                     Sz_B := 64;
                  end if;
               end if;
               -- Ensure signed PIR integer storage width holds the subtype's scaled bounds
               -- (e.g. unsigned 7-bit fixed point 0.0..8.0 with delta 2**-4 has bound 128 > 127).
               if Is_Void_Tree (Rng) and then not Is_Void_Tree (B) and then KIND (B) = DN_FIXED then
                  Rng := D (SM_RANGE, B);
               end if;
               if not Is_Void_Tree (Rng) and then KIND (Rng) = DN_RANGE then
                  declare
                     Lo_V : constant TREE := Safe_SM_Value (D (AS_EXP1, Rng));
                     Hi_V : constant TREE := Safe_SM_Value (D (AS_EXP2, Rng));
                     Lo_T, Hi_T : Integer_64;
                     Ovf_L, Ovf_H : Boolean;
                  begin
                     if Has_Static_Val (Lo_V) and then Has_Static_Val (Hi_V) then
                        Eval_Fixed_Ticks_Exact_Checked (Lo_V, R, Lo_T, Ovf_L, Force_64 => True);
                        Eval_Fixed_Ticks_Exact_Checked (Hi_V, R, Hi_T, Ovf_H, Force_64 => True);
                        if Ovf_L or else Ovf_H then
                           Need_B := 64;
                        else
                           declare
                              Mn : constant Integer_64 := Min_I64 (Lo_T, Hi_T);
                              Mx : constant Integer_64 := Max_I64 (Lo_T, Hi_T);
                           begin
                              -- Fixed-point ticks are always signed PIR integers
                              if Mn >= -128 and then Mx <= 127 then
                                 Need_B := 8;
                              elsif Mn >= -32768 and then Mx <= 32767 then
                                 Need_B := 16;
                              elsif Mn >= -2147483648 and then Mx <= 2147483647 then
                                 Need_B := 32;
                              else
                                 Need_B := 64;
                              end if;
                           end;
                        end if;
                     end if;
                  end;
               end if;
               return Max_Nat (Sz_B, Need_B);
            end;
         when others =>
            return 64;
      end case;
   end Scalar_Bits;

   function Pir_Scalar_Type (T : TREE) return String is
      R : constant TREE := Resolve_Type_Spec (T);
      Bits : constant Natural := Scalar_Bits (R);
   begin
      if Is_Void_Tree (R) then
         return "i32";
      end if;
      if Is_Access_Type (R) then
         return "ptr";
      elsif Is_Float_Type (R) then
         if Bits <= 32 then return "f32"; else return "f64"; end if;
      else
         case Bits is
            when 8  => return "i8";
            when 16 => return "i16";
            when 32 => return "i32";
            when others => return "i64";
         end case;
      end if;
   end Pir_Scalar_Type;

   function Pow2_Floor (V : IEEE_Float_64) return IEEE_Float_64 is
      Bits : constant Unsigned_64 := F64_To_U64 (V);
      Sign : constant Unsigned_64 := Bit_And (Shift_Right (Bits, 63), U64_One);
      Exp  : constant Unsigned_64 := Bit_And (Shift_Right (Bits, 52), U64_Exp_Mask);
      Frac : constant Unsigned_64 := Bit_And (Bits, U64_Mant_Mask);
   begin
      if Sign /= U64_Zero or else (Exp = U64_Zero and then Frac = U64_Zero) or else Exp = U64_Exp_Mask then
         return 1.0;
      end if;
      if Exp > U64_Zero then
         -- Normal positive finite f64: drop mantissa bits -> exact floor power of 2 in O(1)
         return U64_To_F64 (Shift_Left (Exp, 52));
      else
         -- Positive subnormal: keep only the highest set bit in Frac
         for B in reverse 0 .. 51 loop
            if Bit_And (Frac, Shift_Left (U64_One, B)) /= U64_Zero then
               return U64_To_F64 (Shift_Left (U64_One, B));
            end if;
         end loop;
         return 1.0;
      end if;
   end Pow2_Floor;

   function Find_Fixed_Small_Node (T : TREE) return TREE is
      Cur : TREE := T;
   begin
      for Step in 1 .. 16 loop
         declare
            R  : constant TREE := Resolve_Type_Spec (Cur);
            B  : constant TREE := Base_Type_Spec (Cur);
            Sm : TREE;
         begin
            if not Is_Void_Tree (B) and then KIND (B) = DN_FIXED then
               Sm := D (CD_IMPL_SMALL, B);
               if Has_Static_Val (Sm) then
                  return Sm;
               end if;
            end if;
            if not Is_Void_Tree (R) and then KIND (R) = DN_FIXED then
               Sm := D (CD_IMPL_SMALL, R);
               if Has_Static_Val (Sm) then
                  return Sm;
               end if;
            end if;
            exit when Is_Void_Tree (B) or else KIND (B) /= DN_FIXED
              or else Is_Void_Tree (D (SM_DERIVED, B));
            declare
               Der : constant TREE := Resolve_Type_Spec (D (SM_DERIVED, B));
            begin
               exit when Is_Void_Tree (Der) or else Der = B or else Der = R or else KIND (Der) /= DN_FIXED;
               Cur := Der;
            end;
         end;
      end loop;
      return CONST_VOID;
   end Find_Fixed_Small_Node;

   -- Representation tick scale: ALWAYS use Base_Type_Spec(T) first so fixed subtypes
   -- with coarser DELTA still share the base type's scaled-integer representation!
   function Fixed_Small (T : TREE) return IEEE_Float_64 is
      Sm  : TREE := Find_Fixed_Small_Node (T);
      Cur : TREE := T;
   begin
      if Has_Static_Val (Sm) then
         return Eval_Float64 (Sm);
      end if;
      for Step in 1 .. 16 loop
         declare
            R : constant TREE := Resolve_Type_Spec (Cur);
            B : constant TREE := Base_Type_Spec (Cur);
         begin
            if not Is_Void_Tree (B) and then KIND (B) = DN_FIXED then
               Sm := D (SM_ACCURACY, B);
               if Has_Static_Val (Sm) then
                  return Pow2_Floor (Eval_Float64 (Sm));
               end if;
            end if;
            if not Is_Void_Tree (R) and then KIND (R) = DN_FIXED then
               Sm := D (SM_ACCURACY, R);
               if Has_Static_Val (Sm) then
                  return Pow2_Floor (Eval_Float64 (Sm));
               end if;
            end if;
            exit when Is_Void_Tree (B) or else KIND (B) /= DN_FIXED
              or else Is_Void_Tree (D (SM_DERIVED, B));
            declare
               Der : constant TREE := Resolve_Type_Spec (D (SM_DERIVED, B));
            begin
               exit when Is_Void_Tree (Der) or else Der = B or else Der = R or else KIND (Der) /= DN_FIXED;
               Cur := Der;
            end;
         end;
      end loop;
      return 1.0E-9;
   end Fixed_Small;

   -- Subtype 'SMALL attribute (for 'SMALL, 'MANTISSA, 'LARGE)
   function Fixed_Attr_Small (T : TREE) return IEEE_Float_64 is
      R  : constant TREE := Resolve_Type_Spec (T);
      B  : constant TREE := Base_Type_Spec (T);
      Sm : TREE;
   begin
      if not Is_Void_Tree (R) and then KIND (R) = DN_FIXED then
         Sm := D (CD_IMPL_SMALL, R);
         if Has_Static_Val (Sm) then
            return Eval_Float64 (Sm);
         end if;
         Sm := D (SM_ACCURACY, R);
         if Has_Static_Val (Sm) then
            return Pow2_Floor (Eval_Float64 (Sm));
         end if;
      end if;
      return Fixed_Small (B);
   end Fixed_Attr_Small;

   function Gcd_U64 (A, B : Unsigned_64) return Unsigned_64 is
      X : Unsigned_64 := A;
      Y : Unsigned_64 := B;
      T : Unsigned_64;
   begin
      while Y /= U64_Zero loop
         T := X mod Y;
         X := Y;
         Y := T;
      end loop;
      if X = U64_Zero then
         return U64_One;
      else
         return X;
      end if;
   end Gcd_U64;

   procedure Decode_Pos_Num_Val_U64
     (Val_Node : TREE;
      Val      : out Unsigned_64;
      Ok       : out Boolean)
   is
      Dig : Big_Limb_Arr;
      Len : Natural;
      Neg : Boolean;
      Tr  : Boolean;
      Acc : Unsigned_64 := U64_Zero;
      Base10K : constant Unsigned_64 := To_U64 (10000);
   begin
      Val := U64_Zero;
      Ok  := False;
      if Is_Void_Tree (Val_Node) or else KIND (Val_Node) /= DN_NUM_VAL then
         return;
      end if;
      Decode_Num_Val_Limbs (Val_Node, Dig, Len, Neg, Tr);
      if Neg or else Tr then
         return;
      end if;
      for I in reverse 1 .. Len loop
         declare
            D_U : constant Unsigned_64 := To_U64 (Long_Integer (Dig (I)));
         begin
            if Acc > (U64_Last - D_U) / Base10K then
               return;
            end if;
            Acc := Acc * Base10K + D_U;
         end;
      end loop;
      if Acc = U64_Zero then
         return;
      end if;
      Val := Acc;
      Ok  := True;
   end Decode_Pos_Num_Val_U64;

   procedure Fixed_Small_Rational_U64
     (T   : TREE;
      Ok  : out Boolean;
      Num : out Unsigned_64;
      Den : out Unsigned_64)
   is
      Sm     : constant TREE := Find_Fixed_Small_Node (T);
      Ok1, Ok2 : Boolean;
      N, D_V : Unsigned_64;
   begin
      Ok  := False;
      Num := U64_One;
      Den := U64_One;
      if not Is_Void_Tree (Sm) and then KIND (Sm) = DN_REAL_VAL then
         Decode_Pos_Num_Val_U64 (D (XD_NUMER, Sm), N, Ok1);
         Decode_Pos_Num_Val_U64 (D (XD_DENOM, Sm), D_V, Ok2);
         if Ok1 and then Ok2 then
            declare
               G : constant Unsigned_64 := Gcd_U64 (N, D_V);
            begin
               Num := N / G;
               Den := D_V / G;
               Ok  := True;
            end;
         end if;
      end if;
   end Fixed_Small_Rational_U64;

   procedure Fixed_Small_Rational
     (T   : TREE;
      Ok  : out Boolean;
      Num : out Integer_64;
      Den : out Integer_64)
   is
      U_Ok   : Boolean;
      UN, UD : Unsigned_64;
      Max63  : constant Unsigned_64 := To_U64 (Integer_64'Last);
   begin
      Ok  := False;
      Num := 1;
      Den := 1;
      Fixed_Small_Rational_U64 (T, U_Ok, UN, UD);
      if U_Ok and then UN <= Max63 and then UD <= Max63 then
         Num := To_I64 (UN);
         Den := To_I64 (UD);
         Ok  := True;
      end if;
   end Fixed_Small_Rational;

   procedure Compare_Static_Real_Exact
     (A   : TREE;
      B   : TREE;
      Cmp : out Integer;
      Ok  : out Boolean)
   is
      AN, AD, BN, BD, LHS, RHS : Big_Limb_Arr;
      ANL, ADL, BNL, BDL, LL, RL : Natural;
      AN_Neg, AD_Neg, BN_Neg, BD_Neg : Boolean := False;
      AN_Tr, AD_Tr, BN_Tr, BD_Tr, L_Tr, R_Tr : Boolean := False;
      A_Zero, B_Zero, A_Neg, B_Neg : Boolean;
      Mag_Cmp : Integer;

      procedure Decode_Real_Parts
        (N    : TREE;
         ND   : out Big_Limb_Arr;
         NL   : out Natural;
         DD   : out Big_Limb_Arr;
         DL   : out Natural;
         Neg  : out Boolean;
         Zero : out Boolean;
         Tr   : out Boolean)
      is
         L_ND   : Big_Limb_Arr := (others => 0);
         L_NL   : Natural := 1;
         L_DD   : Big_Limb_Arr := (others => 0);
         L_DL   : Natural := 1;
         N_Neg, D_Neg : Boolean := False;
         N_Tr, D_Tr   : Boolean := False;
         L_Zero : Boolean := True;
      begin
         L_DD (1) := 1;
         ND := L_ND; NL := 1;
         DD := L_DD; DL := 1;
         Neg := False; Zero := True; Tr := True;
         if Is_Void_Tree (N) then
            return;
         end if;
         if KIND (N) = DN_NUM_VAL then
            Decode_Num_Val_Limbs (N, L_ND, L_NL, N_Neg, N_Tr);
            Tr := N_Tr;
         elsif KIND (N) = DN_REAL_VAL then
            Decode_Num_Val_Limbs (D (XD_NUMER, N), L_ND, L_NL, N_Neg, N_Tr);
            Decode_Num_Val_Limbs (D (XD_DENOM, N), L_DD, L_DL, D_Neg, D_Tr);
            Tr := N_Tr or else D_Tr or else (L_DL = 1 and then L_DD (1) = 0);
         else
            return;
         end if;
         L_Zero := (L_NL = 1 and then L_ND (1) = 0);
         ND   := L_ND;
         NL   := L_NL;
         DD   := L_DD;
         DL   := L_DL;
         Zero := L_Zero;
         Neg  := (not L_Zero) and then (N_Neg xor D_Neg);
      end Decode_Real_Parts;
   begin
      Cmp := 0;
      Ok  := False;
      Decode_Real_Parts (A, AN, ANL, AD, ADL, A_Neg, A_Zero, AN_Tr);
      Decode_Real_Parts (B, BN, BNL, BD, BDL, B_Neg, B_Zero, BN_Tr);
      pragma Unreferenced (AD_Neg, BD_Neg, AD_Tr, BD_Tr, AN_Neg, BN_Neg);
      if AN_Tr or else BN_Tr then
         return;
      end if;
      if A_Zero and then B_Zero then
         Cmp := 0; Ok := True; return;
      elsif A_Neg and then not B_Neg then
         Cmp := -1; Ok := True; return;
      elsif not A_Neg and then B_Neg then
         Cmp := 1; Ok := True; return;
      end if;
      Mul_Big (AN, ANL, BD, BDL, LHS, LL, L_Tr);
      Mul_Big (BN, BNL, AD, ADL, RHS, RL, R_Tr);
      if L_Tr or else R_Tr then
         return;
      end if;
      Mag_Cmp := Cmp_Big (LHS, LL, RHS, RL);
      if A_Neg then
         Cmp := -Mag_Cmp;
      else
         Cmp := Mag_Cmp;
      end if;
      Ok := True;
   end Compare_Static_Real_Exact;

   procedure Eval_Fixed_Ticks_Exact_Checked
     (SV                     : TREE;
      Fixed_T                : TREE;
      Val                    : out Integer_64;
      Ovf                    : out Boolean;
      Force_64               : Boolean := False;
      Round_Outward          : Boolean := False;
      Allow_Upper_Bound_Clamp : Boolean := False)
   is
      BT         : constant TREE := Base_Type_Spec (Fixed_T);
      Bits       : Natural;
      Min_I      : Integer_64;
      Max_I      : Integer_64;
      Sm_Node    : constant TREE := Find_Fixed_Small_Node (Fixed_T);
      Used_Exact : Boolean := False;
      Do_Clamp   : Boolean;
   begin
      if Force_64 then
         Bits := 64;
      elsif not Is_Void_Tree (BT) then
         Bits := Scalar_Bits (BT);
      else
         Bits := Scalar_Bits (Fixed_T);
      end if;
      Do_Clamp := Allow_Upper_Bound_Clamp and then Bits >= 64;
      if Bits >= 64 then
         Min_I := Integer_64'First;
         Max_I := Integer_64'Last;
      else
         Min_I := -To_I64 (Shift_Left (U64_One, Bits - 1));
         Max_I := To_I64 (Shift_Left (U64_One, Bits - 1) - U64_One);
      end if;
      Val := 0;
      Ovf := False;
      if not Is_Void_Tree (Sm_Node) and then KIND (Sm_Node) = DN_REAL_VAL
        and then not Is_Void_Tree (SV)
        and then (KIND (SV) = DN_REAL_VAL or else KIND (SV) = DN_NUM_VAL)
      then
         declare
            VN_D, VD_D, SN_D, SD_D, Num_P, Den_P : Big_Limb_Arr;
            VN_L, VD_L, SN_L, SD_L, NP_L, DP_L   : Natural;
            VN_Neg, VD_Neg, SN_Neg, SD_Neg       : Boolean := False;
            VN_Tr, VD_Tr, SN_Tr, SD_Tr           : Boolean := False;
            NP_Tr, DP_Tr                         : Boolean := False;
         begin
            if KIND (SV) = DN_NUM_VAL then
               Decode_Num_Val_Limbs (SV, VN_D, VN_L, VN_Neg, VN_Tr);
               VD_D := (others => 0);
               VD_D (1) := 1;
               VD_L := 1;
            else
               Decode_Num_Val_Limbs (D (XD_NUMER, SV), VN_D, VN_L, VN_Neg, VN_Tr);
               Decode_Num_Val_Limbs (D (XD_DENOM, SV), VD_D, VD_L, VD_Neg, VD_Tr);
            end if;
            Decode_Num_Val_Limbs (D (XD_NUMER, Sm_Node), SN_D, SN_L, SN_Neg, SN_Tr);
            Decode_Num_Val_Limbs (D (XD_DENOM, Sm_Node), SD_D, SD_L, SD_Neg, SD_Tr);
            if not VN_Tr and then not VD_Tr and then not SN_Tr and then not SD_Tr
              and then not SN_Neg and then not SD_Neg
            then
               -- (VN / VD) / (SN / SD) = (VN * SD) / (VD * SN) in exact arbitrary-precision base-10000
               Mul_Big (VN_D, VN_L, SD_D, SD_L, Num_P, NP_L, NP_Tr);
               Mul_Big (VD_D, VD_L, SN_D, SN_L, Den_P, DP_L, DP_Tr);
               if not NP_Tr and then not DP_Tr and then not (DP_L = 1 and then Den_P (1) = 0) then
                  Eval_Big_Rational_To_I64_Checked
                    (Num_P, NP_L, Den_P, DP_L, VN_Neg xor VD_Neg,
                     Min_I, Max_I, Do_Clamp, Val, Ovf, Round_Outward => Round_Outward);
                  Used_Exact := True;
               end if;
            end if;
         end;
      end if;
      if not Used_Exact then
         declare
            Sm   : constant IEEE_Float_64 := Fixed_Small (Fixed_T);
            FVal : constant IEEE_Float_64 := Eval_Float64 (SV);
            Rat  : IEEE_Float_64 := 0.0;
            Ok   : Boolean;
         begin
            if Sm > 0.0 then
               Rat := FVal / Sm;
            end if;
            Round_F64_To_I64_Checked
              (Rat, Val, Ok,
               Min_I                => Min_I,
               Max_I                => Max_I,
               Allow_Pos_2_63_Clamp => Do_Clamp,
               Round_Outward        => Round_Outward);
            Ovf := not Ok;
         end;
      end if;
   end Eval_Fixed_Ticks_Exact_Checked;

   function Fixed_Delta_Aft_Exact (Del_T : TREE) return Integer is
      N_Digs, D_Digs, Tmp : Big_Limb_Arr;
      Ten_Arr             : Big_Limb_Arr := (others => 0);
      N_Len, D_Len, T_Len : Natural;
      N_Neg, D_Neg        : Boolean;
      N_Tr, D_Tr, T_Tr    : Boolean;
      N                   : Integer := 1;
   begin
      Ten_Arr (1) := 10;
      if Is_Void_Tree (Del_T) or else KIND (Del_T) /= DN_REAL_VAL then
         return 0;
      end if;
      Decode_Num_Val_Limbs (D (XD_NUMER, Del_T), N_Digs, N_Len, N_Neg, N_Tr);
      Decode_Num_Val_Limbs (D (XD_DENOM, Del_T), D_Digs, D_Len, D_Neg, D_Tr);
      if N_Tr or else D_Tr or else N_Neg or else D_Neg
        or else (N_Len = 1 and then N_Digs (1) = 0)
        or else (D_Len = 1 and then D_Digs (1) = 0)
      then
         return 0;
      end if;
      Mul_Big (N_Digs, N_Len, Ten_Arr, 1, Tmp, T_Len, T_Tr);
      if T_Tr then
         return 0;
      end if;
      N_Digs := Tmp;
      N_Len  := T_Len;
      while N < 38 and then Cmp_Big (N_Digs, N_Len, D_Digs, D_Len) < 0 loop
         N := N + 1;
         Mul_Big (N_Digs, N_Len, Ten_Arr, 1, Tmp, T_Len, T_Tr);
         exit when T_Tr;
         N_Digs := Tmp;
         N_Len  := T_Len;
      end loop;
      return N;
   end Fixed_Delta_Aft_Exact;

   -- Subtype 'DELTA attribute
   function Fixed_Delta (T : TREE) return IEEE_Float_64 is
      R  : constant TREE := Resolve_Type_Spec (T);
      B  : constant TREE := Base_Type_Spec (T);
      Ac : TREE;
   begin
      if not Is_Void_Tree (R) and then KIND (R) = DN_FIXED then
         Ac := D (SM_ACCURACY, R);
         if Has_Static_Val (Ac) then
            return Eval_Float64 (Ac);
         end if;
      end if;
      if not Is_Void_Tree (B) and then KIND (B) = DN_FIXED then
         Ac := D (SM_ACCURACY, B);
         if Has_Static_Val (Ac) then
            return Eval_Float64 (Ac);
         end if;
      end if;
      return Fixed_Small (T);
   end Fixed_Delta;

   procedure Get_Range_Bounds
     (Range_Node : TREE;
      Lo, Hi     : out A83_Bits.Integer_64;
      Valid      : out Boolean)
   is
   begin
      Lo    := 0;
      Hi    := 0;
      Valid := False;
      if not Is_Void_Tree (Range_Node) and then KIND (Range_Node) = DN_RANGE then
         declare
            V1 : constant TREE := Safe_SM_Value (D (AS_EXP1, Range_Node));
            V2 : constant TREE := Safe_SM_Value (D (AS_EXP2, Range_Node));
         begin
            if Has_Static_Val (V1) and then Has_Static_Val (V2) then
               Lo    := Eval_Int64 (V1);
               Hi    := Eval_Int64 (V2);
               Valid := True;
            end if;
         end;
      end if;
   end Get_Range_Bounds;

   procedure Get_Discrete_Bounds
     (T      : TREE;
      Static : out Boolean;
      First  : out Integer_64;
      Last   : out Integer_64)
   is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      Static := False;
      First := 0;
      Last := 0;
      if Is_Void_Tree (R) then
         return;
      end if;
      if KIND (R) = DN_INTEGER or else KIND (R) = DN_ENUMERATION then
         Get_Range_Bounds (D (SM_RANGE, R), First, Last, Static);
      end if;
   end Get_Discrete_Bounds;

   function Enclosing_Package_Name (Id : TREE) return String is
      Cur : TREE := Id;
   begin
      for Depth in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         if KIND (Cur) in CLASS_SOURCE_NAME then
            declare
               Reg : constant TREE := D (XD_REGION, Cur);
            begin
               exit when Is_Void_Tree (Reg);
               if KIND (Reg) = DN_PACKAGE_ID then
                  declare
                     N : constant String := Sym_Name (Reg);
                  begin
                     if N /= "_STANDRD" then
                        return N;
                     end if;
                  end;
               end if;
               Cur := Reg;
            end;
         else
            exit;
         end if;
      end loop;
      return "";
   end Enclosing_Package_Name;

   function Is_Predefined_Standard_Pkg (Pkg_Id : TREE) return Boolean is
   begin
      if Is_Void_Tree (Pkg_Id) or else KIND (Pkg_Id) /= DN_PACKAGE_ID then
         return False;
      end if;
      declare
         N : constant String := Sym_Name (Pkg_Id);
      begin
         if N = "_STANDRD" then
            return True;
         elsif N = "STANDARD" then
            declare
               Reg : constant TREE := D (XD_REGION, Pkg_Id);
            begin
               return Is_Void_Tree (Reg) or else Sym_Name (Reg) = "_STANDRD";
            end;
         end if;
      end;
      return False;
   end Is_Predefined_Standard_Pkg;

   function Is_Predefined_Top_Decl (Id : TREE) return Boolean is
      Can : constant TREE := Canonical_Def (Id);
      Reg : TREE;
   begin
      if Is_Void_Tree (Can) or else KIND (Can) not in CLASS_SOURCE_NAME then
         return False;
      end if;
      Reg := D (XD_REGION, Can);
      return Is_Void_Tree (Reg) or else Is_Predefined_Standard_Pkg (Reg);
   end Is_Predefined_Top_Decl;

   function Is_Predefined_Top_Pkg (Pkg_Id : TREE; Name : String) return Boolean is
      Can : constant TREE := Canonical_Def (Pkg_Id);
   begin
      if Is_Void_Tree (Can) or else KIND (Can) /= DN_PACKAGE_ID then
         return False;
      end if;
      return Sym_Name (Can) = Name and then Is_Predefined_Top_Decl (Can);
   end Is_Predefined_Top_Pkg;

   function Is_Task_Body_Local (Id : TREE) return Boolean is
      Cur : TREE := Canonical_Def (Id);
   begin
      if Is_Void_Tree (Cur) or else KIND (Cur) not in CLASS_SOURCE_NAME then
         return False;
      end if;
      Cur := D (XD_REGION, Cur);
      for Depth in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         if KIND (Cur) = DN_TASK_BODY_ID
           or else (KIND (Cur) in CLASS_TYPE_NAME and then Is_Task_Type (D (SM_TYPE_SPEC, Cur)))
           or else (KIND (Cur) = DN_VARIABLE_ID and then Is_Task_Type (D (SM_OBJ_TYPE, Cur)))
         then
            return True;
         elsif KIND (Cur) = DN_PACKAGE_ID then
            if Is_Predefined_Standard_Pkg (Cur) then
               return False;
            end if;
            Cur := D (XD_REGION, Cur);
         else
            return False;
         end if;
      end loop;
      return False;
   end Is_Task_Body_Local;

   function Selected_Name_Chain
     (N        : TREE;
      Sep      : String := ".";
      Sanitize : Boolean := False) return String
   is
      function Leaf (Node : TREE) return String is
         Raw : constant String := Sym_Name (Node);
      begin
         if Sanitize then
            return Sanitize_Ident (Raw);
         end if;
         return A83_Strings.To_Lower (Raw);
      end Leaf;
   begin
      if Is_Void_Tree (N) then
         return "";
      elsif KIND (N) = DN_SELECTED then
         return Selected_Name_Chain (D (AS_NAME, N), Sep, Sanitize) & Sep & Leaf (D (AS_DESIGNATOR, N));
      else
         return Leaf (N);
      end if;
   end Selected_Name_Chain;

   function Qualified_Ada_Name (Id : TREE) return String is
      Parts : Unbounded_String;
      Cur   : TREE := Canonical_Def (Id);
   begin
      for Depth in 1 .. 16 loop
         exit when Is_Void_Tree (Cur);
         declare
            N : constant String := Sym_Name (Cur);
         begin
            if N'Length > 0 and then N /= "_STANDRD" and then not Is_Predefined_Standard_Pkg (Cur) then
               if Length (Parts) = 0 then
                  Parts := To_Unbounded_String (Sanitize_Ident (N));
               else
                  Parts := To_Unbounded_String (Sanitize_Ident (N) & "__") & Parts;
               end if;
            end if;
         end;
         if KIND (Cur) in CLASS_SOURCE_NAME then
            Cur := D (XD_REGION, Cur);
         else
            exit;
         end if;
      end loop;
      return To_String (Parts);
   end Qualified_Ada_Name;

   function Is_Library_Level (Id : TREE) return Boolean is
      Cur : TREE := Canonical_Def (Id);
   begin
      if Is_Void_Tree (Cur) or else KIND (Cur) not in CLASS_SOURCE_NAME then
         return False;
      end if;
      Cur := D (XD_REGION, Cur);
      for Depth in 1 .. 16 loop
         if Is_Void_Tree (Cur) then
            return True;
         end if;
         if KIND (Cur) = DN_PACKAGE_ID then
            if Is_Predefined_Standard_Pkg (Cur) then
               return True;
            end if;
            Cur := D (XD_REGION, Cur);
         else
            return False;
         end if;
      end loop;
      return False;
   end Is_Library_Level;

   function Is_Unsigned_Scalar (T : TREE; Pir_Type : String) return Boolean is
      R : constant TREE := Resolve_Type_Spec (T);
   begin
      if Is_Void_Tree (R) then
         return False;
      end if;
      if KIND (R) = DN_ENUMERATION then
         return True;
      end if;
      if KIND (R) = DN_INTEGER then
         declare
            St_R : Boolean := False;
            Lo_R, Hi_R : Integer_64 := 0;
            BT   : constant TREE := Base_Type_Spec (R);
            function Fits_Unsigned (Node : TREE) return Boolean is
               St     : Boolean := False;
               Lo, Hi : Integer_64 := 0;
            begin
               if Is_Void_Tree (Node) then
                  return False;
               end if;
               Get_Discrete_Bounds (Node, St, Lo, Hi);
               if St and then Lo >= 0 then
                  if Pir_Type = "i8" and then Hi > 127 then
                     return True;
                  elsif Pir_Type = "i16" and then Hi > 32767 then
                     return True;
                  elsif Pir_Type = "i32" and then Hi > 2147483647 then
                     return True;
                  end if;
               end if;
               return False;
            end Fits_Unsigned;
         begin
            -- Check subtype R first (handles `type U8 is range 0..255; for U8'Size use 8;` where
            -- DIANA's anonymous base type is signed -32768..32767), then fall back to base type
            -- and its first-named subtype when R is non-negative, dynamic, or the anonymous base type.
            if Fits_Unsigned (R) then
               return True;
            end if;
            Get_Discrete_Bounds (R, St_R, Lo_R, Hi_R);
            if not St_R or else Lo_R >= 0 or else R = BT then
               if Fits_Unsigned (BT) then
                  return True;
               end if;
               if not Is_Void_Tree (BT) and then KIND (BT) in CLASS_NON_TASK then
                  declare
                     SN : constant TREE := D (XD_SOURCE_NAME, BT);
                  begin
                     if not Is_Void_Tree (SN) and then KIND (SN) = DN_TYPE_ID then
                        return Fits_Unsigned (D (SM_TYPE_SPEC, SN));
                     end if;
                  end;
               end if;
            end if;
         end;
      end if;
      return False;
   end Is_Unsigned_Scalar;

   function Decode_Ada_String_Lit (Raw : String) return String is
      Res : Unbounded_String;
      I   : Integer := Raw'First;
      Fin : Integer := Raw'Last;
   begin
      if Raw'Length >= 2 and then Raw (I) = '"' and then Raw (Fin) = '"' then
         I := I + 1;
         Fin := Fin - 1;
      end if;
      while I <= Fin loop
         if Raw (I) = '"' and then I + 1 <= Fin and then Raw (I + 1) = '"' then
            Append (Res, '"');
            I := I + 2;
         else
            Append (Res, Raw (I));
            I := I + 1;
         end if;
      end loop;
      return To_String (Res);
   end Decode_Ada_String_Lit;

   procedure For_Each_Comp_Decl (CL : TREE) is
      DS    : TREE;
      Decls : SEQ_TYPE;
      Decl  : TREE;
   begin
      if Is_Void_Tree (CL) then
         return;
      end if;
      DS := D (AS_DECL_S, CL);
      if Is_Void_Tree (DS) then
         return;
      end if;
      Decls := LIST (DS);
      while not IS_EMPTY (Decls) loop
         POP (Decls, Decl);
         if KIND (Decl) = DN_VARIABLE_DECL then
            declare
               NS_Node : constant TREE := D (AS_SOURCE_NAME_S, Decl);
            begin
               if not Is_Void_Tree (NS_Node) then
                  declare
                     Names : SEQ_TYPE := LIST (NS_Node);
                     CID   : TREE;
                  begin
                     while not IS_EMPTY (Names) loop
                        POP (Names, CID);
                        On_Comp_Id (CID, Decl);
                     end loop;
                  end;
               end if;
            end;
         end if;
      end loop;
   end For_Each_Comp_Decl;

   function Type_Contains_Task_Generic (Raw_T : TREE; Depth : Natural := 0) return Boolean is
      R : constant TREE := Resolve_T (Raw_T);
   begin
      if Is_Void_Tree (R) or else Depth > 32 then
         return False;
      end if;
      if Is_Task_Type (R) then
         return True;
      elsif Is_Constrained_Array (R) or else KIND (R) = DN_ARRAY then
         declare
            BT : constant TREE := Base_T (R);
         begin
            return not Is_Void_Tree (BT) and then KIND (BT) = DN_ARRAY
              and then Type_Contains_Task_Generic (D (SM_COMP_TYPE, BT), Depth + 1);
         end;
      elsif Is_Record_Type (R) then
         declare
            BT : constant TREE := Base_T (R);

            function Comp_List_Has_Task (CL : TREE; Dp : Natural) return Boolean is
            begin
               if Is_Void_Tree (CL) or else Dp > 32 then
                  return False;
               end if;
               if not Is_Void_Tree (D (AS_DECL_S, CL)) then
                  declare
                     DL : SEQ_TYPE := LIST (D (AS_DECL_S, CL));
                     It : TREE;
                  begin
                     while not IS_EMPTY (DL) loop
                        POP (DL, It);
                        if KIND (It) = DN_VARIABLE_DECL then
                           declare
                              CID : constant TREE := HEAD (LIST (D (AS_SOURCE_NAME_S, It)));
                           begin
                              if Type_Contains_Task_Generic (D (SM_OBJ_TYPE, CID), Dp + 1) then
                                 return True;
                              end if;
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
                           if KIND (VN) = DN_VARIANT
                             and then Comp_List_Has_Task (D (AS_COMP_LIST, VN), Dp + 1)
                           then
                              return True;
                           end if;
                        end loop;
                     end;
                  end if;
               end;
               return False;
            end Comp_List_Has_Task;
         begin
            if not Is_Void_Tree (BT) and then KIND (BT) = DN_RECORD then
               return Comp_List_Has_Task (D (SM_COMP_LIST, BT), Depth);
            end if;
         end;
      end if;
      return False;
   end Type_Contains_Task_Generic;

   function Type_Contains_Task_AST_Inst is new Type_Contains_Task_Generic
     (Resolve_T => Resolve_Type_Spec,
      Base_T    => Base_Type_Spec);

   function Type_Contains_Task_AST (Raw_T : TREE; Depth : Natural := 0) return Boolean is
   begin
      return Type_Contains_Task_AST_Inst (Raw_T, Depth);
   end Type_Contains_Task_AST;

   procedure Get_Source_Pos
     (Node  : TREE;
      Line  : out Natural;
      Col   : out Natural;
      Valid : out Boolean)
   is
      N_Idx : Integer;
      N_Sz  : Integer;
      A_Sub : Integer;
      SP    : TREE := CONST_VOID;
      Found : Boolean := False;
   begin
      Line := 0;
      Col := 1;
      Valid := False;
      if Is_Void_Tree (Node) or else Node.TPG <= 0 or else Node.TLN = ZERO_BYTE then
         return;
      end if;
      N_Idx := Integer (Node.TTY);
      if N_Idx < 0 or else N_Idx > DIANATBL.MAX_NODE then
         return;
      end if;
      N_Sz := DIANATBL.N_SPEC (N_Idx).NS_SIZE;
      A_Sub := DIANATBL.N_SPEC (N_Idx).NS_FIRST_A;
      for I in 1 .. N_Sz loop
         if A_Sub >= 1 and then A_Sub <= DIANATBL.MAX_NODE_ATTR then
            if DIANATBL.A_SPEC (A_Sub).AS_ATNBR = ATTRIBUTE_NAME'Pos (LX_SRCPOS) then
               SP := DABS (I, Node);
               Found := True;
               exit;
            end if;
         end if;
         A_Sub := A_Sub + 1;
      end loop;
      if not Found or else SP = CONST_VIRGIN or else SP.TPG >= 0 or else SP.TLN = ZERO_BYTE then
         return;
      end if;
      declare
         SL : constant TREE := GET_SOURCE_LINE (SP);
         LN : constant Integer := DI (XD_NUMBER, SL);
         CN : constant Natural := GET_SOURCE_COL (SP);
      begin
         if LN > 0 then
            Line := Natural (LN);
            if CN > 0 then
               Col := CN;
            else
               Col := 1;
            end if;
            Valid := True;
         end if;
      end;
   end Get_Source_Pos;

   function Get_Source_File_Name (User_Root : TREE) return String is
      SN : TREE;
   begin
      if Is_Void_Tree (User_Root) or else User_Root.TPG <= 0 or else User_Root.TLN = ZERO_BYTE then
         return "";
      end if;
      SN := D (XD_SOURCENAME, User_Root);
      if Is_Void_Tree (SN) then
         return "";
      end if;
      return PRINTNAME (SN);
   end Get_Source_File_Name;

end Diana_Util;
