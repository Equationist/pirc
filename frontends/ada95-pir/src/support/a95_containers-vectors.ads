-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 generic dynamic vector package (non-tagged so instantiable at any nesting level).
-- Replaces Ada.Containers.Vectors.
-- Note: Vector assignment is a shallow handle copy (with monotonic Used tracking to prevent
-- Append/Delete/Replace_Element after shrink from clobbering prefixes); use Copy_Vector
-- when an independent deep copy is required.

generic
   type Index_Type is range <>;
   type Element_Type is private;
   with function "=" (Left, Right : Element_Type) return Boolean is <>;
package A95_Containers.Vectors is

   type Vector is private;

   function Empty_Vector return Vector;
   function Length (V : Vector) return Count_Type;
   function Is_Empty (V : Vector) return Boolean;
   function First_Index (V : Vector) return Index_Type;
   function Last_Index (V : Vector) return Index_Type'Base;

   function Element (V : Vector; Index : Index_Type) return Element_Type;
   function First_Element (V : Vector) return Element_Type;
   function Last_Element (V : Vector) return Element_Type;
   function Contains (V : Vector; Item : Element_Type) return Boolean;

   procedure Append (V : in out Vector; Item : Element_Type);
   procedure Append_Unique (V : in out Vector; Item : Element_Type);
   procedure Insert (V : in out Vector; Before : Index_Type; Item : Element_Type);
   procedure Replace_Element (V : in out Vector; Index : Index_Type; Item : Element_Type);
   procedure Delete_Last (V : in out Vector);
   procedure Delete (V : in out Vector; Index : Index_Type);
   procedure Clear (V : in out Vector);
   procedure Reserve_Capacity (V : in out Vector; Capacity : Count_Type);
   procedure Copy_Vector (Target : out Vector; Source : Vector);

   function "=" (Left, Right : Vector) return Boolean;

private

   type Elem_Array is array (Positive range <>) of Element_Type;

   type Vec_Buf (Cap : Positive) is record
      Used : Natural := 0;
      Data : Elem_Array (1 .. Cap);
   end record;

   type Vec_Buf_Acc is access Vec_Buf;

   type Vector is record
      Buf : Vec_Buf_Acc := null;
      Len : Natural     := 0;
   end record;

end A95_Containers.Vectors;
