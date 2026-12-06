-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 generic hashed map package (separate chaining with auto-rehash).
-- Replaces Ada.Containers.Hashed_Maps.

generic
   type Key_Type is private;
   type Element_Type is private;
   with function Hash (Key : Key_Type) return Natural;
   with function Equivalent_Keys (Left, Right : Key_Type) return Boolean is "=";
package A83_Hash_Maps is

   type Map is private;
   type Cursor is private;

   No_Element : constant Cursor;

   function Empty_Map return Map;
   function Is_Empty (M : Map) return Boolean;
   function Length (M : Map) return Natural;

   function Contains (M : Map; Key : Key_Type) return Boolean;
   function Element (M : Map; Key : Key_Type) return Element_Type;
   function Find (M : Map; Key : Key_Type) return Cursor;

   function Has_Element (C : Cursor) return Boolean;
   function Key (C : Cursor) return Key_Type;
   function Element (C : Cursor) return Element_Type;
   function First (M : Map) return Cursor;
   procedure Next (C : in out Cursor);

   procedure Include (M : in out Map; Key : Key_Type; New_Item : Element_Type);
   procedure Insert (M : in out Map; Key : Key_Type; New_Item : Element_Type);
   procedure Replace (M : in out Map; Key : Key_Type; New_Item : Element_Type);
   procedure Delete (M : in out Map; Key : Key_Type);
   procedure Exclude (M : in out Map; Key : Key_Type);
   procedure Clear (M : in out Map);
   procedure Copy_Map (Target : out Map; Source : Map);

   -- Monotonic write revision tracking (for O(1) overlay/change-set capture)
   function Current_Rev (M : Map) return Natural;
   procedure Copy_Since_Rev (Target : out Map; Source : Map; Since_Rev : Natural);

   -- Overlay support (replaces Ada 2005 formal-package U32_Map_Overlay)
   type Overlay_State is private;
   procedure Apply_Overlay (Target : in out Map; Src : Map; S : in out Overlay_State);
   procedure Restore_Overlay (Target : in out Map; S : Overlay_State);

private

   type Entry_Node;
   type Node_Acc is access Entry_Node;

   type Entry_Node is record
      K    : Key_Type;
      V    : Element_Type;
      Rev  : Natural := 0;
      Next : Node_Acc := null;
   end record;

   type Bucket_Array is array (Positive range <>) of Node_Acc;

   type Table_Rec (NBuckets : Positive) is record
      Count   : Natural := 0;
      Cur_Rev : Natural := 0;
      Buckets : Bucket_Array (1 .. NBuckets) := (others => null);
   end record;

   type Table_Acc is access Table_Rec;

   type Map is record
      Tbl : Table_Acc := null;
   end record;

   type Cursor is record
      Tbl    : Table_Acc := null;
      Bucket : Natural   := 0;
      Node   : Node_Acc  := null;
   end record;

   No_Element : constant Cursor := (Tbl => null, Bucket => 0, Node => null);

   type Added_Key_Node;
   type Added_Key_Acc is access Added_Key_Node;
   type Added_Key_Node is record
      K    : Key_Type;
      Next : Added_Key_Acc := null;
   end record;

   type Overlay_State is record
      Saved : Map;
      Added : Added_Key_Acc := null;
   end record;

end A83_Hash_Maps;
