-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Leaf identifier types for the Ada 95 ASIS 2.0 node store and compiler.

with Ada.Containers;
with Interfaces;

package A95_Ids is

   type Context_Id is new Interfaces.Unsigned_32;
   type Unit_Id    is new Interfaces.Unsigned_32;
   type Node_Id    is new Interfaces.Unsigned_32;
   type Name_Id    is new Interfaces.Unsigned_32;
   type Sem_Id     is new Interfaces.Unsigned_32;

   Nil_Context_Id : constant Context_Id := 0;
   Nil_Unit_Id    : constant Unit_Id    := 0;
   Nil_Node_Id    : constant Node_Id    := 0;
   Nil_Name_Id    : constant Name_Id    := 0;
   Nil_Sem_Id     : constant Sem_Id     := 0;

   type List_Slice is record
      First  : Natural := 0;
      Length : Natural := 0;
   end record;

   Empty_Slice : constant List_Slice := (First => 0, Length => 0);

   type Source_Span is record
      First_Line : Natural := 0;
      First_Col  : Natural := 0;
      Last_Line  : Natural := 0;
      Last_Col   : Natural := 0;
   end record;

   Nil_Source_Span : constant Source_Span := (0, 0, 0, 0);

   function Hash (K : Context_Id) return Ada.Containers.Hash_Type is
     (Ada.Containers.Hash_Type (K));

   function Hash (K : Unit_Id) return Ada.Containers.Hash_Type is
     (Ada.Containers.Hash_Type (K));

   function Hash (K : Node_Id) return Ada.Containers.Hash_Type is
     (Ada.Containers.Hash_Type (K));

   function Hash (K : Name_Id) return Ada.Containers.Hash_Type is
     (Ada.Containers.Hash_Type (K));

   function Hash (K : Sem_Id) return Ada.Containers.Hash_Type is
     (Ada.Containers.Hash_Type (K));

end A95_Ids;
