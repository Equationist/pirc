-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A95_Containers.Vectors is

   function Next_Cap (Need : Positive) return Positive is
      C : Positive := 8;
   begin
      while C < Need loop
         if C > Positive'Last / 2 then
            return Need;
         end if;
         C := C * 2;
      end loop;
      return C;
   end Next_Cap;

   function Empty_Vector return Vector is
      Res : Vector;
   begin
      return Res;
   end Empty_Vector;

   function Length (V : Vector) return Count_Type is
   begin
      return Count_Type (V.Len);
   end Length;

   function Is_Empty (V : Vector) return Boolean is
   begin
      return V.Len = 0;
   end Is_Empty;

   function First_Index (V : Vector) return Index_Type is
      pragma Unreferenced (V);
   begin
      return Index_Type'First;
   end First_Index;

   function Last_Index (V : Vector) return Index_Type'Base is
   begin
      if V.Len = 0 then
         return Index_Type'First - 1;
      end if;
      return Index_Type'First + Index_Type'Base (V.Len - 1);
   end Last_Index;

   function Element (V : Vector; Index : Index_Type) return Element_Type is
      Pos : constant Integer := Integer (Index - Index_Type'First) + 1;
   begin
      if Pos < 1 or else Pos > V.Len or else V.Buf = null then
         raise Constraint_Error;
      end if;
      return V.Buf.Data (Pos);
   end Element;

   function First_Element (V : Vector) return Element_Type is
   begin
      if V.Len = 0 or else V.Buf = null then
         raise Constraint_Error;
      end if;
      return V.Buf.Data (1);
   end First_Element;

   function Last_Element (V : Vector) return Element_Type is
   begin
      if V.Len = 0 or else V.Buf = null then
         raise Constraint_Error;
      end if;
      return V.Buf.Data (V.Len);
   end Last_Element;

   function Contains (V : Vector; Item : Element_Type) return Boolean is
   begin
      if V.Buf = null then
         return False;
      end if;
      for I in 1 .. V.Len loop
         if V.Buf.Data (I) = Item then
            return True;
         end if;
      end loop;
      return False;
   end Contains;

   procedure Append (V : in out Vector; Item : Element_Type) is
      New_Len : constant Positive := V.Len + 1;
      New_Cap : Positive;
      New_Buf : Vec_Buf_Acc;
   begin
      if V.Buf /= null
        and then V.Buf.Used = V.Len
        and then New_Len <= V.Buf.Cap
      then
         V.Buf.Data (New_Len) := Item;
         V.Buf.Used := New_Len;
         V.Len := New_Len;
      else
         New_Cap := Next_Cap (New_Len);
         New_Buf := new Vec_Buf (New_Cap);
         if V.Len > 0 and then V.Buf /= null then
            for I in 1 .. V.Len loop
               New_Buf.Data (I) := V.Buf.Data (I);
            end loop;
         end if;
         New_Buf.Data (New_Len) := Item;
         New_Buf.Used := New_Len;
         V.Buf := New_Buf;
         V.Len := New_Len;
      end if;
   end Append;

   procedure Append_Unique (V : in out Vector; Item : Element_Type) is
   begin
      if not Contains (V, Item) then
         Append (V, Item);
      end if;
   end Append_Unique;

   procedure Insert (V : in out Vector; Before : Index_Type; Item : Element_Type) is
      Pos     : constant Integer := Integer (Before - Index_Type'First) + 1;
      New_Len : Positive;
      New_Cap : Positive;
      New_Buf : Vec_Buf_Acc;
   begin
      if Pos < 1 or else Pos > V.Len + 1 then
         raise Constraint_Error;
      end if;
      if Pos = V.Len + 1 then
         Append (V, Item);
         return;
      end if;
      New_Len := V.Len + 1;
      if V.Buf /= null
        and then V.Buf.Used = V.Len
        and then New_Len <= V.Buf.Cap
      then
         for I in reverse Pos + 1 .. New_Len loop
            V.Buf.Data (I) := V.Buf.Data (I - 1);
         end loop;
         V.Buf.Data (Pos) := Item;
         V.Buf.Used := New_Len;
         V.Len := New_Len;
      else
         New_Cap := Next_Cap (New_Len);
         New_Buf := new Vec_Buf (New_Cap);
         if V.Buf /= null then
            for I in 1 .. Pos - 1 loop
               New_Buf.Data (I) := V.Buf.Data (I);
            end loop;
            for I in Pos .. V.Len loop
               New_Buf.Data (I + 1) := V.Buf.Data (I);
            end loop;
         end if;
         New_Buf.Data (Pos) := Item;
         New_Buf.Used := New_Len;
         V.Buf := New_Buf;
         V.Len := New_Len;
      end if;
   end Insert;

   procedure Replace_Element (V : in out Vector; Index : Index_Type; Item : Element_Type) is
      Pos     : constant Integer := Integer (Index - Index_Type'First) + 1;
      New_Cap : Positive;
      New_Buf : Vec_Buf_Acc;
   begin
      if Pos < 1 or else Pos > V.Len or else V.Buf = null then
         raise Constraint_Error;
      end if;
      if V.Buf.Used /= V.Len then
         New_Cap := Next_Cap (V.Len);
         New_Buf := new Vec_Buf (New_Cap);
         for I in 1 .. V.Len loop
            New_Buf.Data (I) := V.Buf.Data (I);
         end loop;
         New_Buf.Used := V.Len;
         V.Buf := New_Buf;
      end if;
      V.Buf.Data (Pos) := Item;
   end Replace_Element;

   procedure Delete_Last (V : in out Vector) is
   begin
      if V.Len = 0 then
         return;
      end if;
      -- Keep V.Buf.Used monotonic so a subsequent Append/Delete/Replace_Element
      -- on a shallow copy reallocates rather than overwriting elements of an older copy.
      V.Len := V.Len - 1;
   end Delete_Last;

   procedure Delete (V : in out Vector; Index : Index_Type) is
      Pos     : constant Integer := Integer (Index - Index_Type'First) + 1;
      New_Cap : Positive;
      New_Buf : Vec_Buf_Acc;
   begin
      if Pos < 1 or else Pos > V.Len or else V.Buf = null then
         raise Constraint_Error;
      end if;
      if V.Buf.Used /= V.Len then
         if V.Len = 1 then
            V.Buf := null;
            V.Len := 0;
            return;
         end if;
         New_Cap := Next_Cap (V.Len - 1);
         New_Buf := new Vec_Buf (New_Cap);
         for I in 1 .. Pos - 1 loop
            New_Buf.Data (I) := V.Buf.Data (I);
         end loop;
         for I in Pos + 1 .. V.Len loop
            New_Buf.Data (I - 1) := V.Buf.Data (I);
         end loop;
         New_Buf.Used := V.Len - 1;
         V.Buf := New_Buf;
         V.Len := V.Len - 1;
      else
         -- Keep V.Buf.Used monotonic (never decrement) for COW safety.
         for I in Pos .. V.Len - 1 loop
            V.Buf.Data (I) := V.Buf.Data (I + 1);
         end loop;
         V.Len := V.Len - 1;
      end if;
   end Delete;

   procedure Clear (V : in out Vector) is
   begin
      V.Buf := null;
      V.Len := 0;
   end Clear;

   procedure Reserve_Capacity (V : in out Vector; Capacity : Count_Type) is
      Cap_N   : constant Natural := Natural (Capacity);
      Need    : Natural;
      New_Cap : Positive;
      New_Buf : Vec_Buf_Acc;
   begin
      if Cap_N = 0 and then V.Len = 0 then
         V.Buf := null;
         return;
      end if;
      if Cap_N <= V.Len and then (V.Buf = null or else V.Buf.Used = V.Len) then
         return;
      end if;
      if V.Buf /= null and then V.Buf.Cap >= Cap_N and then V.Buf.Used = V.Len then
         return;
      end if;
      Need := Natural'Max (Cap_N, V.Len);
      New_Cap := Next_Cap (Need);
      New_Buf := new Vec_Buf (New_Cap);
      if V.Len > 0 and then V.Buf /= null then
         for I in 1 .. V.Len loop
            New_Buf.Data (I) := V.Buf.Data (I);
         end loop;
      end if;
      New_Buf.Used := V.Len;
      V.Buf := New_Buf;
   end Reserve_Capacity;

   procedure Copy_Vector (Target : out Vector; Source : Vector) is
      Res : Vector;
   begin
      if Source.Len > 0 and then Source.Buf /= null then
         Reserve_Capacity (Res, Count_Type (Source.Len));
         for I in 1 .. Source.Len loop
            Res.Buf.Data (I) := Source.Buf.Data (I);
         end loop;
         Res.Buf.Used := Source.Len;
         Res.Len := Source.Len;
      end if;
      Target := Res;
   end Copy_Vector;

   function "=" (Left, Right : Vector) return Boolean is
   begin
      if Left.Len /= Right.Len then
         return False;
      end if;
      for I in 1 .. Left.Len loop
         if not (Left.Buf.Data (I) = Right.Buf.Data (I)) then
            return False;
         end if;
      end loop;
      return True;
   end "=";

end A95_Containers.Vectors;
