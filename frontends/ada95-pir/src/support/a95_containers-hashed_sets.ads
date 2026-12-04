-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 generic hashed set package.
-- Replaces Ada.Containers.Hashed_Sets.
-- Note: Set assignment is a shallow handle copy (both variables alias the same hash table);
-- use Copy_Set to create an independent deep copy (e.g., before mutating during iteration).

generic
   type Element_Type is private;
   with function Hash (Element : Element_Type) return Hash_Type;
   with function Equivalent_Elements (Left, Right : Element_Type) return Boolean is "=";
   with function "=" (Left, Right : Element_Type) return Boolean is <>;
package A95_Containers.Hashed_Sets is

   pragma Unreferenced ("=");

   type Set is private;
   type Cursor is private;

   No_Element : constant Cursor;

   function Empty_Set return Set;
   function Is_Empty (S : Set) return Boolean;
   function Length (S : Set) return Count_Type;

   function Contains (S : Set; Item : Element_Type) return Boolean;
   function Find (S : Set; Item : Element_Type) return Cursor;

   function Has_Element (C : Cursor) return Boolean;
   function Element (C : Cursor) return Element_Type;
   function First (S : Set) return Cursor;
   procedure Next (C : in out Cursor);

   procedure Include (S : in out Set; New_Item : Element_Type);
   procedure Insert (S : in out Set; New_Item : Element_Type);
   procedure Delete (S : in out Set; Item : Element_Type);
   procedure Exclude (S : in out Set; Item : Element_Type);
   procedure Clear (S : in out Set);
   procedure Copy_Set (Target : out Set; Source : Set);

private

   type Entry_Node;
   type Node_Acc is access Entry_Node;

   type Entry_Node is record
      E    : Element_Type;
      Next : Node_Acc := null;
   end record;

   type Bucket_Array is array (Positive range <>) of Node_Acc;

   type Table_Rec (NBuckets : Positive) is record
      Count   : Natural := 0;
      Buckets : Bucket_Array (1 .. NBuckets) := (others => null);
   end record;

   type Table_Acc is access Table_Rec;

   type Set is record
      Tbl : Table_Acc := null;
   end record;

   type Cursor is record
      Tbl    : Table_Acc := null;
      Bucket : Natural   := 0;
      Node   : Node_Acc  := null;
   end record;

   No_Element : constant Cursor := (Tbl => null, Bucket => 0, Node => null);

end A95_Containers.Hashed_Sets;
