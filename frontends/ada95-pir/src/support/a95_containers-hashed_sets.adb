-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A95_Containers.Hashed_Sets is

   Init_Buckets : constant Positive := 32;

   function Bucket_Of (Tbl : Table_Acc; E : Element_Type) return Positive is
   begin
      return Positive ((Hash (E) mod Hash_Type (Tbl.NBuckets)) + 1);
   end Bucket_Of;

   procedure Grow (S : in out Set) is
      New_N   : Positive;
      New_Tbl : Table_Acc;
      Cur     : Node_Acc;
      Nxt     : Node_Acc;
      B       : Positive;
   begin
      if S.Tbl = null then
         S.Tbl := new Table_Rec (Init_Buckets);
         return;
      end if;
      if S.Tbl.NBuckets > Positive'Last / 2 then
         return;
      end if;
      New_N := S.Tbl.NBuckets * 2;
      New_Tbl := new Table_Rec (New_N);
      New_Tbl.Count := S.Tbl.Count;
      for I in 1 .. S.Tbl.NBuckets loop
         Cur := S.Tbl.Buckets (I);
         while Cur /= null loop
            Nxt := Cur.Next;
            B := Positive ((Hash (Cur.E) mod Hash_Type (New_N)) + 1);
            Cur.Next := New_Tbl.Buckets (B);
            New_Tbl.Buckets (B) := Cur;
            Cur := Nxt;
         end loop;
      end loop;
      S.Tbl := New_Tbl;
   end Grow;

   function Empty_Set return Set is
      Res : Set;
   begin
      return Res;
   end Empty_Set;

   function Is_Empty (S : Set) return Boolean is
   begin
      return S.Tbl = null or else S.Tbl.Count = 0;
   end Is_Empty;

   function Length (S : Set) return Count_Type is
   begin
      if S.Tbl = null then
         return 0;
      end if;
      return Count_Type (S.Tbl.Count);
   end Length;

   function Find (S : Set; Item : Element_Type) return Cursor is
      B   : Positive;
      Cur : Node_Acc;
   begin
      if S.Tbl = null or else S.Tbl.Count = 0 then
         return No_Element;
      end if;
      B := Bucket_Of (S.Tbl, Item);
      Cur := S.Tbl.Buckets (B);
      while Cur /= null loop
         if Equivalent_Elements (Cur.E, Item) then
            return (Tbl => S.Tbl, Bucket => B, Node => Cur);
         end if;
         Cur := Cur.Next;
      end loop;
      return No_Element;
   end Find;

   function Contains (S : Set; Item : Element_Type) return Boolean is
   begin
      return Has_Element (Find (S, Item));
   end Contains;

   function Has_Element (C : Cursor) return Boolean is
   begin
      return C.Node /= null;
   end Has_Element;

   function Element (C : Cursor) return Element_Type is
   begin
      if C.Node = null then
         raise Constraint_Error;
      end if;
      return C.Node.E;
   end Element;

   function First (S : Set) return Cursor is
   begin
      if S.Tbl = null or else S.Tbl.Count = 0 then
         return No_Element;
      end if;
      for I in 1 .. S.Tbl.NBuckets loop
         if S.Tbl.Buckets (I) /= null then
            return (Tbl => S.Tbl, Bucket => I, Node => S.Tbl.Buckets (I));
         end if;
      end loop;
      return No_Element;
   end First;

   procedure Next (C : in out Cursor) is
      I : Natural;
   begin
      if C.Node = null or else C.Tbl = null then
         C := No_Element;
         return;
      end if;
      if C.Node.Next /= null then
         C.Node := C.Node.Next;
         return;
      end if;
      I := C.Bucket + 1;
      while I <= C.Tbl.NBuckets loop
         if C.Tbl.Buckets (I) /= null then
            C.Bucket := I;
            C.Node := C.Tbl.Buckets (I);
            return;
         end if;
         I := I + 1;
      end loop;
      C := No_Element;
   end Next;

   procedure Include (S : in out Set; New_Item : Element_Type) is
      B   : Positive;
      Cur : Node_Acc;
      N   : Node_Acc;
   begin
      if S.Tbl = null then
         Grow (S);
      end if;
      B := Bucket_Of (S.Tbl, New_Item);
      Cur := S.Tbl.Buckets (B);
      while Cur /= null loop
         if Equivalent_Elements (Cur.E, New_Item) then
            Cur.E := New_Item;
            return;
         end if;
         Cur := Cur.Next;
      end loop;
      if S.Tbl.NBuckets <= Positive'Last / 2
        and then S.Tbl.Count >= (S.Tbl.NBuckets / 4) * 3
      then
         Grow (S);
         B := Bucket_Of (S.Tbl, New_Item);
      end if;
      N := new Entry_Node'(E => New_Item, Next => S.Tbl.Buckets (B));
      S.Tbl.Buckets (B) := N;
      S.Tbl.Count := S.Tbl.Count + 1;
   end Include;

   procedure Insert (S : in out Set; New_Item : Element_Type) is
   begin
      if Contains (S, New_Item) then
         raise Constraint_Error;
      end if;
      Include (S, New_Item);
   end Insert;

   procedure Exclude (S : in out Set; Item : Element_Type) is
      B    : Positive;
      Prev : Node_Acc := null;
      Cur  : Node_Acc;
   begin
      if S.Tbl = null or else S.Tbl.Count = 0 then
         return;
      end if;
      B := Bucket_Of (S.Tbl, Item);
      Cur := S.Tbl.Buckets (B);
      while Cur /= null loop
         if Equivalent_Elements (Cur.E, Item) then
            if Prev = null then
               S.Tbl.Buckets (B) := Cur.Next;
            else
               Prev.Next := Cur.Next;
            end if;
            S.Tbl.Count := S.Tbl.Count - 1;
            return;
         end if;
         Prev := Cur;
         Cur := Cur.Next;
      end loop;
   end Exclude;

   procedure Delete (S : in out Set; Item : Element_Type) is
   begin
      if not Contains (S, Item) then
         raise Constraint_Error;
      end if;
      Exclude (S, Item);
   end Delete;

   procedure Clear (S : in out Set) is
   begin
      S.Tbl := null;
   end Clear;

   procedure Copy_Set (Target : out Set; Source : Set) is
      Res : Set;
      C   : Cursor := First (Source);
   begin
      while Has_Element (C) loop
         Include (Res, Element (C));
         Next (C);
      end loop;
      Target := Res;
   end Copy_Set;

end A95_Containers.Hashed_Sets;
