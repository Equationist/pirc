-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A95_Ids is

   function Hash (K : Context_Id) return A95_Containers.Hash_Type is
   begin
      return A95_Containers.Hash_Type (K);
   end Hash;

   function Hash (K : Unit_Id) return A95_Containers.Hash_Type is
   begin
      return A95_Containers.Hash_Type (K);
   end Hash;

   function Hash (K : Node_Id) return A95_Containers.Hash_Type is
   begin
      return A95_Containers.Hash_Type (K);
   end Hash;

   function Hash (K : Name_Id) return A95_Containers.Hash_Type is
   begin
      return A95_Containers.Hash_Type (K);
   end Hash;

   function Hash (K : Sem_Id) return A95_Containers.Hash_Type is
   begin
      return A95_Containers.Hash_Type (K);
   end Hash;

end A95_Ids;
