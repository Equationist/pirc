-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Implementation body.

with Ada.Strings.Wide_Unbounded;
with Asis.Exceptions;
with Asis.Store;

package body Asis.Implementation is

   use Ada.Strings.Wide_Unbounded;

   Current_Status    : Asis.Errors.Error_Kinds := Asis.Errors.Not_An_Error;
   Current_Diagnosis : Unbounded_Wide_String   := Null_Unbounded_Wide_String;

   function ASIS_Version return Wide_String is
   begin
      return "2.0.R";
   end ASIS_Version;

   function ASIS_Implementor return Wide_String is
   begin
      return "ada95-pir";
   end ASIS_Implementor;

   function ASIS_Implementor_Version return Wide_String is
   begin
      return "0.1.0";
   end ASIS_Implementor_Version;

   function ASIS_Implementor_Information return Wide_String is
   begin
      return "ada95-pir ASIS 2.0 (ISO/IEC 15291:1999) implementation (BSD-3-Clause)";
   end ASIS_Implementor_Information;

   function Is_Initialized return Boolean is
   begin
      return Asis.Store.Is_Initialized;
   end Is_Initialized;

   procedure Initialize (Parameters : in Wide_String := "") is
   begin
      if Asis.Store.Is_Initialized then
         return;
      end if;
      Current_Status    := Asis.Errors.Not_An_Error;
      Current_Diagnosis := Null_Unbounded_Wide_String;
      Asis.Store.Initialize (Parameters);
   end Initialize;

   function Is_Finalized return Boolean is
   begin
      return not Asis.Store.Is_Initialized;
   end Is_Finalized;

   procedure Finalize (Parameters : in Wide_String := "") is
   begin
      if not Asis.Store.Is_Initialized then
         return;
      end if;
      Asis.Store.Finalize (Parameters);
      Current_Status    := Asis.Errors.Not_An_Error;
      Current_Diagnosis := Null_Unbounded_Wide_String;
   end Finalize;

   function Status return Asis.Errors.Error_Kinds is
   begin
      return Current_Status;
   end Status;

   function Diagnosis return Wide_String is
   begin
      return To_Wide_String (Current_Diagnosis);
   end Diagnosis;

   procedure Set_Status
     (Status    : in Asis.Errors.Error_Kinds := Asis.Errors.Not_An_Error;
      Diagnosis : in Wide_String             := "")
   is
      use type Asis.Errors.Error_Kinds;
   begin
      if Status = Asis.Errors.Not_An_Error and then Diagnosis'Length > 0 then
         Current_Status    := Asis.Errors.Internal_Error;
         Current_Diagnosis := Null_Unbounded_Wide_String;
         raise Asis.Exceptions.ASIS_Failed;
      end if;

      Current_Status    := Status;
      Current_Diagnosis := To_Unbounded_Wide_String (Diagnosis);
   end Set_Status;

end Asis.Implementation;
