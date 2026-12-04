-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Ids implementation.

with Interfaces;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Ids is

   use A95_Ids;
   use Asis.Errors;
   use Asis.Exceptions;
   use Asis.Store;

   -- =========================================================================
   -- 21.2 Hash
   -- =========================================================================

   function Hash (The_Id : in Id) return Asis.ASIS_Integer is
      use Interfaces;
      H : Unsigned_32;
   begin
      if Is_Nil (The_Id) then
         return 0;
      end if;
      H := Unsigned_32 (The_Id.Node) * 2654435761
        xor (Unsigned_32 (The_Id.Unit) * 40503);
      H := H xor Shift_Right (H, 16);
      return Asis.ASIS_Integer (H and 16#7FFF_FFFF#);
   end Hash;

   -- =========================================================================
   -- 21.3 "<"
   -- =========================================================================

   function "<"
     (Left  : in Id;
      Right : in Id) return Boolean
   is
   begin
      if Left.Unit /= Right.Unit then
         return Left.Unit < Right.Unit;
      end if;
      return Left.Node < Right.Node;
   end "<";

   -- =========================================================================
   -- 21.4 ">"
   -- =========================================================================

   function ">"
     (Left  : in Id;
      Right : in Id) return Boolean
   is
   begin
      return Right < Left;
   end ">";

   -- =========================================================================
   -- 21.5 Is_Nil
   -- =========================================================================

   function Is_Nil (Right : in Id) return Boolean is
   begin
      return Right.Node = Nil_Node_Id;
   end Is_Nil;

   -- =========================================================================
   -- 21.6 Is_Equal
   -- =========================================================================

   function Is_Equal
     (Left  : in Id;
      Right : in Id) return Boolean
   is
   begin
      if Is_Nil (Left) and then Is_Nil (Right) then
         return True;
      end if;
      return Left.Unit = Right.Unit and then Left.Node = Right.Node;
   end Is_Equal;

   -- =========================================================================
   -- 21.7 Create_Id
   -- =========================================================================

   function Create_Id (Element : in Asis.Element) return Id is
      N : constant Node_Id := Elem_Node (Element);
      U : Unit_Id := Elem_Unit (Element);
   begin
      if N = Nil_Node_Id then
         return Nil_Id;
      end if;

      if U = Nil_Unit_Id and then Node_Valid (N) then
         U := Get_Node (N).Unit;
      end if;

      return (Unit => U, Node => N);
   end Create_Id;

   -- =========================================================================
   -- 21.8 Create_Element
   -- =========================================================================

   function Create_Element
     (The_Id      : in Id;
      The_Context : in Asis.Context) return Asis.Element
   is
      Ctx : constant Context_Id := Get_Context_Id (The_Context);
   begin
      if Ctx = Nil_Context_Id
        or else not Context_Exists (Ctx)
        or else not Context_Is_Open (Ctx)
      then
         Asis.Implementation.Set_Status
           (Status    => Value_Error,
            Diagnosis => To_Wide ("Asis.Ids.Create_Element: Context is not open"));
         raise ASIS_Inappropriate_Context;
      end if;

      if Is_Nil (The_Id) then
         return Nil_Element;
      end if;

      if The_Id.Unit = Nil_Unit_Id or else not Unit_Valid (The_Id.Unit) then
         Asis.Implementation.Set_Status
           (Status    => Value_Error,
            Diagnosis => To_Wide ("Asis.Ids.Create_Element: No such unit"));
         raise ASIS_Inappropriate_Element;
      end if;

      declare
         URec     : constant Unit_Rec := Get_Unit (The_Id.Unit);
         In_Ctx   : Boolean := URec.Ctx = Ctx;
      begin
         if not In_Ctx then
            declare
               Units : constant Unit_Vecs.Vector := Context_Units (Ctx);
            begin
               for I in 1 .. Natural (Unit_Vecs.Length (Units)) loop
                  if Unit_Vecs.Element (Units, I) = The_Id.Unit then
                     In_Ctx := True;
                     exit;
                  end if;
               end loop;
            end;
         end if;

         if not In_Ctx then
            Asis.Implementation.Set_Status
              (Status    => Value_Error,
               Diagnosis => To_Wide ("Asis.Ids.Create_Element: No such unit in Context"));
            raise ASIS_Inappropriate_Element;
         end if;
      end;

      if not Node_Valid (The_Id.Node)
        or else Get_Node (The_Id.Node).Unit /= The_Id.Unit
      then
         Asis.Implementation.Set_Status
           (Status    => Value_Error,
            Diagnosis => To_Wide ("Asis.Ids.Create_Element: Element is inconsistent"));
         raise ASIS_Inappropriate_Element;
      end if;

      return Make_Elem (Ctx, The_Id.Unit, The_Id.Node);
   end Create_Element;

   -- =========================================================================
   -- 21.9 Debug_Image
   -- =========================================================================

   function Debug_Image (The_Id : in Id) return Wide_String is
   begin
      if Is_Nil (The_Id) then
         return "Nil_Id";
      end if;

      return To_Wide
        ("Id[unit=" & Trim_Img (Unit_Id'Image (The_Id.Unit)) &
         " node=" & Trim_Img (Node_Id'Image (The_Id.Node)) & "]");
   end Debug_Image;

end Asis.Ids;
