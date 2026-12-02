-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Compilation_Units.Times body.

with Asis.Store;

package body Asis.Compilation_Units.Times is

   function Time_Of_Last_Update
     (Compilation_Unit : in Asis.Compilation_Unit) return Ada.Calendar.Time
   is
   begin
      if not Exists (Compilation_Unit) then
         return Nil_ASIS_Time;
      end if;
      return Asis.Store.Get_Unit (Asis.Store.CU_Id (Compilation_Unit)).Time_Of_Update;
   end Time_Of_Last_Update;

   function Compilation_CPU_Duration
     (Compilation_Unit : in Asis.Compilation_Unit) return Standard.Duration
   is
      pragma Unreferenced (Compilation_Unit);
   begin
      return 0.0;
   end Compilation_CPU_Duration;

   function Attribute_Time
     (Compilation_Unit : in Asis.Compilation_Unit;
      Attribute        : in Wide_String) return Ada.Calendar.Time
   is
      pragma Unreferenced (Compilation_Unit, Attribute);
   begin
      return Nil_ASIS_Time;
   end Attribute_Time;

end Asis.Compilation_Units.Times;
