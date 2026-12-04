-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Ada_Environments body.

with Ada.Strings.Unbounded;
with A95_Ids;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Ada_Environments is

   use A95_Ids;
   use Ada.Strings.Unbounded;

   function Default_Name return Wide_String is
   begin
      return "";
   end Default_Name;

   function Default_Parameters return Wide_String is
   begin
      return "";
   end Default_Parameters;

   procedure Associate
     (The_Context : in out Asis.Context;
      Name        : in     Wide_String;
      Parameters  : in     Wide_String := Default_Parameters)
   is
   begin
      if Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Ada_Environments.Associate: Context is already open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      Asis.Store.Associate_Context
        (Ctx        => The_Context,
         Name       => Asis.Store.From_Wide (Name),
         Parameters => Asis.Store.From_Wide (Parameters));
   end Associate;

   procedure Open (The_Context : in out Asis.Context) is
   begin
      if not Has_Associations (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Ada_Environments.Open: Context has no associations");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      if Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Ada_Environments.Open: Context is already open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      Asis.Store.Open_Context (The_Context);
   end Open;

   procedure Close (The_Context : in out Asis.Context) is
   begin
      if not Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Ada_Environments.Close: Context is not open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      Asis.Store.Close_Context (The_Context);
   end Close;

   procedure Dissociate (The_Context : in out Asis.Context) is
   begin
      if Is_Open (The_Context) then
         Asis.Implementation.Set_Status
           (Status    => Asis.Errors.Use_Error,
            Diagnosis => "Asis.Ada_Environments.Dissociate: Context is open");
         raise Asis.Exceptions.ASIS_Inappropriate_Context;
      end if;

      if Has_Associations (The_Context) then
         Asis.Store.Dissociate_Context (The_Context);
      end if;
   end Dissociate;

   function Units_Match_Set
     (Left_Id  : Context_Id;
      Right_Id : Context_Id) return Boolean
   is
      L_Units : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Left_Id);
      R_Units : constant Asis.Store.Unit_Vecs.Vector := Asis.Store.Context_Units (Right_Id);

      function Has_Unit
        (Vec : Asis.Store.Unit_Vecs.Vector;
         Rec : Asis.Store.Unit_Rec) return Boolean
      is
         Target_Name : constant String := Asis.Store.To_Lower (To_String (Rec.Full_Name));
      begin
         for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (Vec)) loop
            declare
               U    : constant Unit_Id := Asis.Store.Unit_Vecs.Element (Vec, I);
               Cand : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
            begin
               if Cand.Exists
                 and then Cand.Kind = Rec.Kind
                 and then Cand.Class = Rec.Class
                 and then Asis.Store.To_Lower (To_String (Cand.Full_Name)) = Target_Name
               then
                  return True;
               end if;
            end;
         end loop;
         return False;
      end Has_Unit;
   begin
      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (L_Units)) loop
         declare
            U   : constant Unit_Id := Asis.Store.Unit_Vecs.Element (L_Units, I);
            Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
         begin
            if Rec.Exists and then Rec.Kind /= A_Configuration_Compilation then
               if not Has_Unit (R_Units, Rec) then
                  return False;
               end if;
            end if;
         end;
      end loop;

      for I in 1 .. Natural (Asis.Store.Unit_Vecs.Length (R_Units)) loop
         declare
            U   : constant Unit_Id := Asis.Store.Unit_Vecs.Element (R_Units, I);
            Rec : constant Asis.Store.Unit_Rec := Asis.Store.Get_Unit (U);
         begin
            if Rec.Exists and then Rec.Kind /= A_Configuration_Compilation then
               if not Has_Unit (L_Units, Rec) then
                  return False;
               end if;
            end if;
         end;
      end loop;

      return True;
   end Units_Match_Set;

   function Is_Equal
     (Left  : in Asis.Context;
      Right : in Asis.Context) return Boolean
   is
      L_Id : constant Context_Id := Asis.Store.Get_Context_Id (Left);
      R_Id : constant Context_Id := Asis.Store.Get_Context_Id (Right);
   begin
      if Is_Open (Left) and then Is_Open (Right) then
         if L_Id = R_Id then
            return True;
         end if;
         return Units_Match_Set (L_Id, R_Id);
      end if;

      if Has_Associations (Left) /= Has_Associations (Right) then
         return False;
      end if;

      return Name (Left) = Name (Right)
        and then Parameters (Left) = Parameters (Right);
   end Is_Equal;

   function Is_Identical
     (Left  : in Asis.Context;
      Right : in Asis.Context) return Boolean
   is
   begin
      return Is_Open (Left)
        and then Is_Open (Right)
        and then Asis.Store.Get_Context_Id (Left) = Asis.Store.Get_Context_Id (Right);
   end Is_Identical;

   function Exists (The_Context : in Asis.Context) return Boolean is
   begin
      return Asis.Store.Context_Exists (Asis.Store.Get_Context_Id (The_Context));
   end Exists;

   function Is_Open (The_Context : in Asis.Context) return Boolean is
   begin
      return Asis.Store.Context_Is_Open (Asis.Store.Get_Context_Id (The_Context));
   end Is_Open;

   function Has_Associations (The_Context : in Asis.Context) return Boolean is
   begin
      return Asis.Store.Context_Exists (Asis.Store.Get_Context_Id (The_Context));
   end Has_Associations;

   function Name (The_Context : in Asis.Context) return Wide_String is
   begin
      if not Has_Associations (The_Context) then
         return "";
      end if;
      return Asis.Store.To_Wide
        (Asis.Store.Context_Name (Asis.Store.Get_Context_Id (The_Context)));
   end Name;

   function Parameters (The_Context : in Asis.Context) return Wide_String is
   begin
      if not Has_Associations (The_Context) then
         return "";
      end if;
      return Asis.Store.To_Wide
        (Asis.Store.Context_Parameters (Asis.Store.Get_Context_Id (The_Context)));
   end Parameters;

   function Debug_Image (The_Context : in Asis.Context) return Wide_String is
      Id : constant Context_Id := Asis.Store.Get_Context_Id (The_Context);
   begin
      if not Has_Associations (The_Context) then
         return "";
      end if;
      return Asis.Store.To_Wide
        ("Context(Id=" & Context_Id'Image (Id)
         & ", Name=""" & Asis.Store.Context_Name (Id)
         & """, Parameters=""" & Asis.Store.Context_Parameters (Id)
         & """, Open=" & Boolean'Image (Asis.Store.Context_Is_Open (Id)) & ")");
   end Debug_Image;

end Asis.Ada_Environments;
