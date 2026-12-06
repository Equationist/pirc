-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A83_Vectors is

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

   function Length (V : Vector) return Natural is
   begin
      return V.Len;
   end Length;

   function Is_Empty (V : Vector) return Boolean is
   begin
      return V.Len = 0;
   end Is_Empty;

   function First_Index (V : Vector) return Index_Type is
   begin
      if V.Len = 0 then
         return Index_Type'First;
      end if;
      return Index_Type'First;
   end First_Index;

   function Last_Index (V : Vector) return Integer is
   begin
      if V.Len = 0 then
         return Integer (Index_Type'First) - 1;
      end if;
      return Integer (Index_Type'First) + V.Len - 1;
   end Last_Index;

   function Element (V : Vector; Index : Index_Type) return Element_Type is
      Pos : constant Integer := Integer (Index) - Integer (Index_Type'First) + 1;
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

   procedure Replace_Element (V : in out Vector; Index : Index_Type; Item : Element_Type) is
      Pos : constant Integer := Integer (Index) - Integer (Index_Type'First) + 1;
   begin
      if Pos < 1 or else Pos > V.Len or else V.Buf = null then
         raise Constraint_Error;
      end if;
      V.Buf.Data (Pos) := Item;
   end Replace_Element;

   procedure Delete_Last (V : in out Vector) is
   begin
      if V.Len = 0 then
         return;
      end if;
      -- Keep V.Buf.Used monotonic so shallow-copied aliases never get
      -- clobbered if Delete_Last is followed by Append.
      V.Len := V.Len - 1;
   end Delete_Last;

   procedure Clear (V : in out Vector) is
   begin
      V.Buf := null;
      V.Len := 0;
   end Clear;

   procedure Reserve_Capacity (V : in out Vector; Cap : Natural) is
      New_Cap : Positive;
      New_Buf : Vec_Buf_Acc;
   begin
      if Cap = 0 then
         return;
      end if;
      if V.Buf /= null and then V.Buf.Cap >= Cap and then V.Buf.Used = V.Len then
         return;
      end if;
      New_Cap := Next_Cap (Cap);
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
         Reserve_Capacity (Res, Source.Len);
         for I in 1 .. Source.Len loop
            Res.Buf.Data (I) := Source.Buf.Data (I);
         end loop;
         Res.Buf.Used := Source.Len;
         Res.Len := Source.Len;
      end if;
      Target := Res;
   end Copy_Vector;

end A83_Vectors;
