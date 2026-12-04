-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A95_Containers.String_Maps is

   function To_U (S : String) return Ada.Strings.Unbounded.Unbounded_String is
   begin
      return Ada.Strings.Unbounded.To_Unbounded_String (S);
   end To_U;

   function Empty_Map return Map is
   begin
      return (M => Inner.Empty_Map);
   end Empty_Map;

   function Is_Empty (M : Map) return Boolean is
   begin
      return Inner.Is_Empty (M.M);
   end Is_Empty;

   function Length (M : Map) return Count_Type is
   begin
      return Inner.Length (M.M);
   end Length;

   function Contains (M : Map; Key : String) return Boolean is
   begin
      return Inner.Contains (M.M, To_U (Key));
   end Contains;

   function Element (M : Map; Key : String) return Element_Type is
   begin
      return Inner.Element (M.M, To_U (Key));
   end Element;

   function Find (M : Map; Key : String) return Cursor is
   begin
      return (C => Inner.Find (M.M, To_U (Key)));
   end Find;

   function Has_Element (C : Cursor) return Boolean is
   begin
      return Inner.Has_Element (C.C);
   end Has_Element;

   function Key (C : Cursor) return String is
   begin
      return Ada.Strings.Unbounded.To_String (Inner.Key (C.C));
   end Key;

   function Element (C : Cursor) return Element_Type is
   begin
      return Inner.Element (C.C);
   end Element;

   function First (M : Map) return Cursor is
   begin
      return (C => Inner.First (M.M));
   end First;

   procedure Next (C : in out Cursor) is
   begin
      Inner.Next (C.C);
   end Next;

   procedure Include (M : in out Map; Key : String; New_Item : Element_Type) is
   begin
      Inner.Include (M.M, To_U (Key), New_Item);
   end Include;

   procedure Insert (M : in out Map; Key : String; New_Item : Element_Type) is
   begin
      Inner.Insert (M.M, To_U (Key), New_Item);
   end Insert;

   procedure Replace (M : in out Map; Key : String; New_Item : Element_Type) is
   begin
      Inner.Replace (M.M, To_U (Key), New_Item);
   end Replace;

   procedure Delete (M : in out Map; Key : String) is
   begin
      Inner.Delete (M.M, To_U (Key));
   end Delete;

   procedure Exclude (M : in out Map; Key : String) is
   begin
      Inner.Exclude (M.M, To_U (Key));
   end Exclude;

   procedure Clear (M : in out Map) is
   begin
      Inner.Clear (M.M);
   end Clear;

   procedure Copy_Map (Target : out Map; Source : Map) is
      Res : Map;
   begin
      Inner.Copy_Map (Res.M, Source.M);
      Target := Res;
   end Copy_Map;

end A95_Containers.String_Maps;
