-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A95_Containers is

   function Hash_String (Key : String) return Hash_Type is
      H : Hash_Type := 16#811C_9DC5#;
   begin
      for I in Key'Range loop
         H := (H xor Hash_Type (Character'Pos (Key (I)))) * 16#0100_0193#;
      end loop;
      return H;
   end Hash_String;

   function Hash_Unbounded_String (Key : Ada.Strings.Unbounded.Unbounded_String) return Hash_Type is
   begin
      return Hash_String (Ada.Strings.Unbounded.To_String (Key));
   end Hash_Unbounded_String;

   function Sel_Str (Cond : Boolean; T, F : String) return String is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Str;

   function Sel_Bool (Cond : Boolean; T, F : Boolean) return Boolean is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Bool;

   function Sel_Int (Cond : Boolean; T, F : Integer) return Integer is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Int;

   function Sel_Nat (Cond : Boolean; T, F : Natural) return Natural is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Nat;

   function Sel_Pos (Cond : Boolean; T, F : Positive) return Positive is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Pos;

   function Sel_I64 (Cond : Boolean; T, F : Interfaces.Integer_64) return Interfaces.Integer_64 is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_I64;

end A95_Containers;
