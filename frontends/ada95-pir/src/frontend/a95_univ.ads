-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Arbitrary-precision Universal Integer (Big_Int) and Universal Real
-- (exact rational Univ_Real) arithmetic for Ada 95 RM 4.9 static evaluation.

with Ada.Containers.Vectors;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Interfaces; use Interfaces;

package A95_Univ is

   -- Sign-magnitude arbitrary-precision integer (base 2**30 limbs, little-endian)
   type Limb is new Unsigned_32;
   package Limb_Vecs is new Ada.Containers.Vectors (Positive, Limb);

   type Big_Int is record
      Neg   : Boolean := False;
      Limbs : Limb_Vecs.Vector; -- empty = 0
   end record;

   -- Exact rational Num / Den (Den > 0, gcd(|Num|, Den) = 1; 0 is 0/1)
   type Univ_Real is record
      Num : Big_Int;
      Den : Big_Int;
   end record;

   type Static_Val_Kind is
     (SV_None,
      SV_Int,
      SV_Real,
      SV_Enum,
      SV_String,
      SV_Null);

   type Static_Val is record
      Kind     : Static_Val_Kind := SV_None;
      Int_Val  : Big_Int;
      Real_Val : Univ_Real;
      Enum_Pos : Integer_64 := 0;
      Str_Val  : Unbounded_String;
   end record;

   -- Big_Int constructors & conversions
   function Zero return Big_Int;
   function One  return Big_Int;
   function From_I64 (V : Integer_64) return Big_Int;
   function From_U64 (V : Unsigned_64) return Big_Int;
   function Is_Zero (A : Big_Int) return Boolean;
   function Is_Neg  (A : Big_Int) return Boolean;
   function Fits_I64 (A : Big_Int) return Boolean;
   function Fits_U64 (A : Big_Int) return Boolean;
   function To_I64 (A : Big_Int) return Integer_64;
   function To_U64 (A : Big_Int) return Unsigned_64;
   function To_F64 (A : Big_Int) return IEEE_Float_64;
   function Image (A : Big_Int) return String;

   -- Big_Int arithmetic & comparisons
   function "="  (A, B : Big_Int) return Boolean;
   function "<"  (A, B : Big_Int) return Boolean;
   function "<=" (A, B : Big_Int) return Boolean;
   function ">"  (A, B : Big_Int) return Boolean;
   function ">=" (A, B : Big_Int) return Boolean;

   function "-"   (A : Big_Int) return Big_Int;
   function "abs" (A : Big_Int) return Big_Int;
   function "+"   (A, B : Big_Int) return Big_Int;
   function "-"   (A, B : Big_Int) return Big_Int;
   function "*"   (A, B : Big_Int) return Big_Int;
   function "/"   (A, B : Big_Int) return Big_Int; -- Ada truncating toward zero
   function "rem" (A, B : Big_Int) return Big_Int; -- Ada rem (sign of A)
   function "mod" (A, B : Big_Int) return Big_Int; -- Ada mod (sign of B)
   function "**"  (A : Big_Int; Exp : Natural) return Big_Int;
   function GCD   (A, B : Big_Int) return Big_Int;

   -- Parse Ada 95 integer literal (decimal or based: 16#FF_FF#E+2)
   procedure Parse_Ada_Int
     (Img : String;
      Val : out Big_Int;
      Ok  : out Boolean);

   -- Univ_Real constructors & conversions
   function Real_Zero return Univ_Real;
   function Real_One  return Univ_Real;
   function Make_Real (N, D : Big_Int) return Univ_Real;
   function From_Big_Int (A : Big_Int) return Univ_Real;
   function From_I64_Real (V : Integer_64) return Univ_Real;
   function From_F64 (V : IEEE_Float_64) return Univ_Real;
   function To_F64 (R : Univ_Real) return IEEE_Float_64;
   function Is_Zero (R : Univ_Real) return Boolean;
   function Is_Neg  (R : Univ_Real) return Boolean;

   -- Univ_Real rounding / conversion to Big_Int (Ada RM 4.6: half away from zero)
   function Trunc_To_Int (R : Univ_Real) return Big_Int;
   function Round_To_Int (R : Univ_Real) return Big_Int;
   function Floor_To_Int (R : Univ_Real) return Big_Int;
   function Ceil_To_Int  (R : Univ_Real) return Big_Int;

   -- Univ_Real arithmetic & comparisons
   function "="  (A, B : Univ_Real) return Boolean;
   function "<"  (A, B : Univ_Real) return Boolean;
   function "<=" (A, B : Univ_Real) return Boolean;
   function ">"  (A, B : Univ_Real) return Boolean;
   function ">=" (A, B : Univ_Real) return Boolean;

   function "-"   (A : Univ_Real) return Univ_Real;
   function "abs" (A : Univ_Real) return Univ_Real;
   function "+"   (A, B : Univ_Real) return Univ_Real;
   function "-"   (A, B : Univ_Real) return Univ_Real;
   function "*"   (A, B : Univ_Real) return Univ_Real;
   function "/"   (A, B : Univ_Real) return Univ_Real;
   function "**"  (A : Univ_Real; Exp : Integer) return Univ_Real;

   -- Parse Ada 95 real literal (decimal or based: 1.5E-3, 16#1.FFFF_FE#E+31)
   procedure Parse_Ada_Real
     (Img : String;
      Val : out Univ_Real;
      Ok  : out Boolean);

   -- Static_Val convenience constructors
   function Make_SV_Int (V : Big_Int) return Static_Val;
   function Make_SV_Int (V : Integer_64) return Static_Val;
   function Make_SV_Real (V : Univ_Real) return Static_Val;
   function Make_SV_Enum (Pos : Integer_64) return Static_Val;
   function Make_SV_String (S : String) return Static_Val;

end A95_Univ;
