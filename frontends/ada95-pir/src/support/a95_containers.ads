-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 container foundation & hash utilities.
-- Replaces Ada.Containers, Ada.Strings.Hash, Ada.Strings.Unbounded.Hash.

with Ada.Strings.Unbounded;
with Interfaces;

package A95_Containers is

   type Hash_Type is mod 2**32;
   type Count_Type is range 0 .. 2**31 - 1;

   function Hash_String (Key : String) return Hash_Type;
   function Hash_Unbounded_String (Key : Ada.Strings.Unbounded.Unbounded_String) return Hash_Type;

   -- Safe literal selection helpers (used only when both branches are trap-free literals)
   function Sel_Str (Cond : Boolean; T, F : String) return String;
   function Sel_Bool (Cond : Boolean; T, F : Boolean) return Boolean;
   function Sel_Int (Cond : Boolean; T, F : Integer) return Integer;
   function Sel_Nat (Cond : Boolean; T, F : Natural) return Natural;
   function Sel_Pos (Cond : Boolean; T, F : Positive) return Positive;
   function Sel_I64 (Cond : Boolean; T, F : Interfaces.Integer_64) return Interfaces.Integer_64;

end A95_Containers;
