-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 dynamic string & string-utility package.
-- Replaces Ada.Strings.*, Ada.Characters.Handling, Ada.Strings.*.Hash.

package A83_Strings is

   type Unbounded_String is private;
   Null_Unbounded_String : constant Unbounded_String;

   function To_Unbounded_String (S : String) return Unbounded_String;
   function To_String (U : Unbounded_String) return String;
   function Length (U : Unbounded_String) return Natural;

   procedure Append (Source : in out Unbounded_String; New_Item : String);
   procedure Append (Source : in out Unbounded_String; New_Item : Character);
   procedure Append (Source : in out Unbounded_String; New_Item : Unbounded_String);

   function Element (Source : Unbounded_String; Index : Positive) return Character;
   function Slice (Source : Unbounded_String; Low : Positive; High : Natural) return String;

   function "&" (Left, Right : Unbounded_String) return Unbounded_String;
   function "&" (Left : Unbounded_String; Right : String) return Unbounded_String;
   function "&" (Left : String; Right : Unbounded_String) return Unbounded_String;
   function "&" (Left : Unbounded_String; Right : Character) return Unbounded_String;
   function "&" (Left : Character; Right : Unbounded_String) return Unbounded_String;

   function Eq (Left, Right : Unbounded_String) return Boolean;
   function Eq (Left : Unbounded_String; Right : String) return Boolean;
   function Eq (Left : String; Right : Unbounded_String) return Boolean;
   function Lt (Left, Right : Unbounded_String) return Boolean;

   function Hash_Str (S : String) return Natural;
   function Hash_UString (U : Unbounded_String) return Natural;

   -- Fixed string utilities (replaces Ada.Strings.Fixed & Ada.Characters.Handling)
   function Index
     (Source   : String;
      Pattern  : String;
      From     : Natural  := 0;
      Backward : Boolean  := False) return Natural;

   function Trim (Source : String) return String;
   function Trim_Left (Source : String) return String;
   function Trim_Right (Source : String) return String;
   function Count_Occ (Source : String; Pattern : String) return Natural;
   function Head (Source : String; Count : Natural; Pad : Character := ' ') return String;
   function Tail (Source : String; Count : Natural; Pad : Character := ' ') return String;

   function To_Lower (C : Character) return Character;
   function To_Lower (S : String) return String;
   function To_Upper (C : Character) return Character;
   function To_Upper (S : String) return String;

   function Starts_With (S : String; Prefix : String) return Boolean;
   function Ends_With (S : String; Suffix : String) return Boolean;

   function Sel_Str (Cond : Boolean; T, F : String) return String;
   function Sel_UStr (Cond : Boolean; T, F : Unbounded_String) return Unbounded_String;
   function Sel_Int (Cond : Boolean; T, F : Integer) return Integer;
   function Sel_I64 (Cond : Boolean; T, F : Long_Integer) return Long_Integer;
   function Sel_Bool (Cond : Boolean; T, F : Boolean) return Boolean;

private

   type Str_Buf (Cap : Positive) is record
      Used : Natural := 0;
      Data : String (1 .. Cap);
   end record;

   type Str_Buf_Acc is access Str_Buf;

   type Unbounded_String is record
      Buf : Str_Buf_Acc := null;
      Len : Natural     := 0;
   end record;

   Null_Unbounded_String : constant Unbounded_String := (Buf => null, Len => 0);

end A83_Strings;
