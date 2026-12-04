-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Ada_Environments.Containers body.

with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Ada_Environments.Containers is

   use A95_Ids;

   procedure Check_Container_Open (The_Container : in Container; Caller : Wide_String) is
   begin
      if The_Container.Ctx = Nil_Context_Id then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Value_Error,
            Diagnosis => Caller & ": Nil_Container");
         raise Asis.Exceptions.ASIS_Inappropriate_Container;
      end if;

      if not Asis.Store.Context_Is_Open (The_Container.Ctx) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => Caller & ": Enclosing_Context is not open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;
   end Check_Container_Open;

   function Filter_Units
     (Ctx_Id    : Context_Id;
      Include_D : Boolean;
      Include_B : Boolean;
      Include_U : Boolean) return Asis.Compilation_Unit_List
   is
      All_U : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Ctx_Id);
      Found : Asis.Store.Unit_Vecs.Vector;
   begin
      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (All_U)) loop
         declare
            U : constant Unit_Id := Asis.Store.Unit_Vecs.Element (All_U, I);
            K : constant Unit_Kinds := Asis.Store.Get_Unit (U).Kind;
         begin
            if (Include_D and then K in A_Procedure .. A_Generic_Package_Renaming)
              or else (Include_B and then K in A_Procedure_Body .. A_Protected_Body_Subunit)
              or else (Include_U and then K = An_Unknown_Unit)
            then
               Asis.Store.Unit_Vecs.Append (Found, U);
            end if;
         end;
      end loop;

      if Asis.Store.Unit_Vecs.Is_Empty (Found) then
         return Nil_Compilation_Unit_List;
      end if;

      declare
         Result : Asis.Compilation_Unit_List (1 .. List_Index (Asis.Store.Unit_Vecs.Length (Found)));
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Found)) loop
            Result (List_Index (I)) := Asis.Store.Make_CU (Ctx_Id, Asis.Store.Unit_Vecs.Element (Found, I));
         end loop;
         return Result;
      end;
   end Filter_Units;

   function Defining_Containers (The_Context : in Asis.Context) return Container_List is
   begin
      if not Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Ada_Environments.Containers.Defining_Containers: Context is not open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      return (1 => (Ctx => Asis.Store.Get_Context_Id (The_Context), Id => 1));
   end Defining_Containers;

   function Enclosing_Context (The_Container : in Container) return Asis.Context is
   begin
      if The_Container.Ctx = Nil_Context_Id then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Value_Error,
            Diagnosis => "Asis.Ada_Environments.Containers.Enclosing_Context: Nil_Container");
         raise Asis.Exceptions.ASIS_Inappropriate_Container;
      end if;

      return (Id => The_Container.Ctx);
   end Enclosing_Context;

   function Library_Unit_Declarations
     (The_Container : in Container) return Asis.Compilation_Unit_List
   is
   begin
      Check_Container_Open
        (The_Container, "Asis.Ada_Environments.Containers.Library_Unit_Declarations");
      return Filter_Units
        (Ctx_Id    => The_Container.Ctx,
         Include_D => True,
         Include_B => False,
         Include_U => False);
   end Library_Unit_Declarations;

   function Compilation_Unit_Bodies
     (The_Container : in Container) return Asis.Compilation_Unit_List
   is
   begin
      Check_Container_Open
        (The_Container, "Asis.Ada_Environments.Containers.Compilation_Unit_Bodies");
      return Filter_Units
        (Ctx_Id    => The_Container.Ctx,
         Include_D => False,
         Include_B => True,
         Include_U => False);
   end Compilation_Unit_Bodies;

   function Compilation_Units
     (The_Container : in Container) return Asis.Compilation_Unit_List
   is
   begin
      Check_Container_Open
        (The_Container, "Asis.Ada_Environments.Containers.Compilation_Units");
      return Filter_Units
        (Ctx_Id    => The_Container.Ctx,
         Include_D => True,
         Include_B => True,
         Include_U => True);
   end Compilation_Units;

   function Is_Equal
     (Left  : in Container;
      Right : in Container) return Boolean
   is
   begin
      if Left.Ctx = Nil_Context_Id and then Right.Ctx = Nil_Context_Id then
         return True;
      end if;
      if Left.Ctx = Nil_Context_Id or else Right.Ctx = Nil_Context_Id then
         return False;
      end if;
      if Left.Ctx = Right.Ctx and then Left.Id = Right.Id then
         return True;
      end if;
      return Is_Equal (Enclosing_Context (Left), Enclosing_Context (Right));
   end Is_Equal;

   function Is_Identical
     (Left  : in Container;
      Right : in Container) return Boolean
   is
   begin
      if Left.Ctx = Nil_Context_Id and then Right.Ctx = Nil_Context_Id then
         return True;
      end if;
      if Left.Ctx = Nil_Context_Id or else Right.Ctx = Nil_Context_Id then
         return False;
      end if;
      return Left.Ctx = Right.Ctx and then Left.Id = Right.Id;
   end Is_Identical;

   function Name (The_Container : in Container) return Wide_String is
   begin
      if The_Container.Ctx = Nil_Context_Id then
         return "";
      end if;
      return Asis.Store.To_Wide (Asis.Store.Context_Name (The_Container.Ctx));
   end Name;

end Asis.Ada_Environments.Containers;
