-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 64-bit signed/unsigned integer and bitwise arithmetic package.
-- Replaces Ada 95 Interfaces (Integer_64, Unsigned_32, Unsigned_64, shifts, masks).

package A83_Bits is

   subtype Integer_64 is Long_Integer;
   subtype Unsigned_32 is Long_Integer range 0 .. 4_294_967_295;
   subtype IEEE_Float_64 is Long_Float;

   type Unsigned_64 is record
      Lo : Unsigned_32;
      Hi : Unsigned_32;
   end record;

   U64_Zero : constant Unsigned_64 := (Lo => 0, Hi => 0);
   U64_One  : constant Unsigned_64 := (Lo => 1, Hi => 0);
   U64_Last : constant Unsigned_64 := (Lo => 4_294_967_295, Hi => 4_294_967_295);

   -- Unsigned_32 helpers
   function U32_Mod (V : Long_Integer) return Unsigned_32;
   function U32_And (A, B : Unsigned_32) return Unsigned_32;
   function U32_Or  (A, B : Unsigned_32) return Unsigned_32;
   function U32_Xor (A, B : Unsigned_32) return Unsigned_32;
   function U32_Shl (A : Unsigned_32; N : Natural) return Unsigned_32;
   function U32_Shr (A : Unsigned_32; N : Natural) return Unsigned_32;
   function U32_Hash (K : Unsigned_32) return Natural;

   -- Unsigned_64 conversions
   function To_U64 (V : Long_Integer) return Unsigned_64;
   function U64_Mod (V : Long_Integer) return Unsigned_64;
   function To_I64 (U : Unsigned_64) return Integer_64;
   function U64_From_Halves (Hi, Lo : Unsigned_32) return Unsigned_64;
   function U64_Hash (K : Unsigned_64) return Natural;

   -- IEEE-754 64-bit float bit reinterpretation (endian-independent via I64)
   function F64_To_U64 (V : Long_Float) return Unsigned_64;
   function U64_To_F64 (U : Unsigned_64) return Long_Float;
   function Is_Finite_F64 (V : IEEE_Float_64) return Boolean;
   function F64_Floor (V : IEEE_Float_64) return IEEE_Float_64;
   function F64_Ceiling (V : IEEE_Float_64) return IEEE_Float_64;
   function F64_Rounding (V : IEEE_Float_64) return IEEE_Float_64;

   -- Scalar min/max helpers (replaces Ada 95 'Min/'Max attributes)
   function Min_Nat (A, B : Natural) return Natural;
   function Max_Nat (A, B : Natural) return Natural;
   function Min_Int (A, B : Integer) return Integer;
   function Max_Int (A, B : Integer) return Integer;
   function Min_I64 (A, B : Integer_64) return Integer_64;
   function Max_I64 (A, B : Integer_64) return Integer_64;

   -- Unsigned_64 arithmetic & comparison (mod 2**64 wrap on +/-/*)
   function "+" (A, B : Unsigned_64) return Unsigned_64;
   function "-" (A, B : Unsigned_64) return Unsigned_64;
   function "*" (A, B : Unsigned_64) return Unsigned_64;
   function "/" (A, B : Unsigned_64) return Unsigned_64;
   function "mod" (A, B : Unsigned_64) return Unsigned_64;
   procedure Cancel_U64 (X, Y : in out Unsigned_64);

   function "<"  (A, B : Unsigned_64) return Boolean;
   function "<=" (A, B : Unsigned_64) return Boolean;
   function ">"  (A, B : Unsigned_64) return Boolean;
   function ">=" (A, B : Unsigned_64) return Boolean;

   -- Unsigned_64 bitwise & shifts
   function Bit_And (A, B : Unsigned_64) return Unsigned_64;
   function Bit_Or  (A, B : Unsigned_64) return Unsigned_64;
   function Bit_Xor (A, B : Unsigned_64) return Unsigned_64;
   function Shift_Left  (A : Unsigned_64; N : Natural) return Unsigned_64;
   function Shift_Right (A : Unsigned_64; N : Natural) return Unsigned_64;

end A83_Bits;
