-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 String-keyed hashed map package.
-- Replaces Ada.Containers.Indefinite_Hashed_Maps (Key_Type => String).
-- Note: Map assignment is a shallow handle copy (both variables alias the same hash table);
-- use Copy_Map to create an independent deep copy.

with Ada.Strings.Unbounded;
with A95_Containers.Hashed_Maps;

generic
   type Element_Type is private;
   with function "=" (Left, Right : Element_Type) return Boolean is <>;
package A95_Containers.String_Maps is

   type Map is private;
   type Cursor is private;

   No_Element : constant Cursor;

   function Empty_Map return Map;
   function Is_Empty (M : Map) return Boolean;
   function Length (M : Map) return Count_Type;

   function Contains (M : Map; Key : String) return Boolean;
   function Element (M : Map; Key : String) return Element_Type;
   function Find (M : Map; Key : String) return Cursor;

   function Has_Element (C : Cursor) return Boolean;
   function Key (C : Cursor) return String;
   function Element (C : Cursor) return Element_Type;
   function First (M : Map) return Cursor;
   procedure Next (C : in out Cursor);

   procedure Include (M : in out Map; Key : String; New_Item : Element_Type);
   procedure Insert (M : in out Map; Key : String; New_Item : Element_Type);
   procedure Replace (M : in out Map; Key : String; New_Item : Element_Type);
   procedure Delete (M : in out Map; Key : String);
   procedure Exclude (M : in out Map; Key : String);
   procedure Clear (M : in out Map);
   procedure Copy_Map (Target : out Map; Source : Map);

private

   use type Ada.Strings.Unbounded.Unbounded_String;

   package Inner is new A95_Containers.Hashed_Maps
     (Key_Type        => Ada.Strings.Unbounded.Unbounded_String,
      Element_Type    => Element_Type,
      Hash            => Hash_Unbounded_String,
      Equivalent_Keys => "=",
      "="             => "=");

   type Map is record
      M : Inner.Map;
   end record;

   type Cursor is record
      C : Inner.Cursor := Inner.No_Element;
   end record;

   No_Element : constant Cursor := (C => Inner.No_Element);

end A95_Containers.String_Maps;
