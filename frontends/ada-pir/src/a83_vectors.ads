-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 generic dynamic vector package.
-- Replaces Ada.Containers.Vectors.

generic
   type Index_Type is range <>;
   type Element_Type is private;
package A83_Vectors is

   type Vector is private;

   function Empty_Vector return Vector;
   function Length (V : Vector) return Natural;
   function Is_Empty (V : Vector) return Boolean;
   function First_Index (V : Vector) return Index_Type;
   function Last_Index (V : Vector) return Integer;

   function Element (V : Vector; Index : Index_Type) return Element_Type;
   function First_Element (V : Vector) return Element_Type;
   function Last_Element (V : Vector) return Element_Type;

   procedure Append (V : in out Vector; Item : Element_Type);
   procedure Replace_Element (V : in out Vector; Index : Index_Type; Item : Element_Type);
   procedure Delete_Last (V : in out Vector);
   procedure Clear (V : in out Vector);
   procedure Reserve_Capacity (V : in out Vector; Cap : Natural);
   procedure Copy_Vector (Target : out Vector; Source : Vector);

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

end A83_Vectors;
