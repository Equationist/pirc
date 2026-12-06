-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A83_Hash_Maps is

   Init_Buckets : constant Positive := 32;

   function Bucket_Of (Tbl : Table_Acc; K : Key_Type) return Positive is
   begin
      return (Hash (K) mod Tbl.NBuckets) + 1;
   end Bucket_Of;

   procedure Grow (M : in out Map) is
      New_N   : Positive;
      New_Tbl : Table_Acc;
      Cur     : Node_Acc;
      Nxt     : Node_Acc;
      B       : Positive;
   begin
      if M.Tbl = null then
         M.Tbl := new Table_Rec (Init_Buckets);
         return;
      end if;
      New_N := M.Tbl.NBuckets * 2;
      New_Tbl := new Table_Rec (New_N);
      New_Tbl.Count   := M.Tbl.Count;
      New_Tbl.Cur_Rev := M.Tbl.Cur_Rev;
      for I in 1 .. M.Tbl.NBuckets loop
         Cur := M.Tbl.Buckets (I);
         while Cur /= null loop
            Nxt := Cur.Next;
            B := (Hash (Cur.K) mod New_N) + 1;
            Cur.Next := New_Tbl.Buckets (B);
            New_Tbl.Buckets (B) := Cur;
            Cur := Nxt;
         end loop;
      end loop;
      M.Tbl := New_Tbl;
   end Grow;

   function Empty_Map return Map is
      Res : Map;
   begin
      return Res;
   end Empty_Map;

   function Is_Empty (M : Map) return Boolean is
   begin
      return M.Tbl = null or else M.Tbl.Count = 0;
   end Is_Empty;

   function Length (M : Map) return Natural is
   begin
      if M.Tbl = null then
         return 0;
      end if;
      return M.Tbl.Count;
   end Length;

   function Find (M : Map; Key : Key_Type) return Cursor is
      B   : Natural;
      Cur : Node_Acc;
   begin
      if M.Tbl = null or else M.Tbl.Count = 0 then
         return No_Element;
      end if;
      B := Bucket_Of (M.Tbl, Key);
      Cur := M.Tbl.Buckets (B);
      while Cur /= null loop
         if Equivalent_Keys (Cur.K, Key) then
            return (Tbl => M.Tbl, Bucket => B, Node => Cur);
         end if;
         Cur := Cur.Next;
      end loop;
      return No_Element;
   end Find;

   function Contains (M : Map; Key : Key_Type) return Boolean is
   begin
      return Has_Element (Find (M, Key));
   end Contains;

   function Element (M : Map; Key : Key_Type) return Element_Type is
      C : constant Cursor := Find (M, Key);
   begin
      if C.Node = null then
         raise Constraint_Error;
      end if;
      return C.Node.V;
   end Element;

   function Has_Element (C : Cursor) return Boolean is
   begin
      return C.Node /= null;
   end Has_Element;

   function Key (C : Cursor) return Key_Type is
   begin
      if C.Node = null then
         raise Constraint_Error;
      end if;
      return C.Node.K;
   end Key;

   function Element (C : Cursor) return Element_Type is
   begin
      if C.Node = null then
         raise Constraint_Error;
      end if;
      return C.Node.V;
   end Element;

   function First (M : Map) return Cursor is
   begin
      if M.Tbl = null or else M.Tbl.Count = 0 then
         return No_Element;
      end if;
      for I in 1 .. M.Tbl.NBuckets loop
         if M.Tbl.Buckets (I) /= null then
            return (Tbl => M.Tbl, Bucket => I, Node => M.Tbl.Buckets (I));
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

   procedure Include (M : in out Map; Key : Key_Type; New_Item : Element_Type) is
      B   : Natural;
      Cur : Node_Acc;
      N   : Node_Acc;
   begin
      if M.Tbl = null then
         Grow (M);
      end if;
      B := Bucket_Of (M.Tbl, Key);
      Cur := M.Tbl.Buckets (B);
      while Cur /= null loop
         if Equivalent_Keys (Cur.K, Key) then
            M.Tbl.Cur_Rev := M.Tbl.Cur_Rev + 1;
            Cur.V   := New_Item;
            Cur.Rev := M.Tbl.Cur_Rev;
            return;
         end if;
         Cur := Cur.Next;
      end loop;
      if Long_Integer (M.Tbl.Count) * 4 >= Long_Integer (M.Tbl.NBuckets) * 3
        and then M.Tbl.NBuckets <= Positive'Last / 2
      then
         Grow (M);
         B := Bucket_Of (M.Tbl, Key);
      end if;
      M.Tbl.Cur_Rev := M.Tbl.Cur_Rev + 1;
      N := new Entry_Node'(K => Key, V => New_Item, Rev => M.Tbl.Cur_Rev, Next => M.Tbl.Buckets (B));
      M.Tbl.Buckets (B) := N;
      M.Tbl.Count := M.Tbl.Count + 1;
   end Include;

   procedure Insert (M : in out Map; Key : Key_Type; New_Item : Element_Type) is
   begin
      if Contains (M, Key) then
         raise Constraint_Error;
      end if;
      Include (M, Key, New_Item);
   end Insert;

   procedure Replace (M : in out Map; Key : Key_Type; New_Item : Element_Type) is
      C : constant Cursor := Find (M, Key);
   begin
      if C.Node = null then
         raise Constraint_Error;
      end if;
      M.Tbl.Cur_Rev := M.Tbl.Cur_Rev + 1;
      C.Node.V   := New_Item;
      C.Node.Rev := M.Tbl.Cur_Rev;
   end Replace;

   procedure Exclude (M : in out Map; Key : Key_Type) is
      B    : Natural;
      Prev : Node_Acc := null;
      Cur  : Node_Acc;
   begin
      if M.Tbl = null or else M.Tbl.Count = 0 then
         return;
      end if;
      B := Bucket_Of (M.Tbl, Key);
      Cur := M.Tbl.Buckets (B);
      while Cur /= null loop
         if Equivalent_Keys (Cur.K, Key) then
            if Prev = null then
               M.Tbl.Buckets (B) := Cur.Next;
            else
               Prev.Next := Cur.Next;
            end if;
            M.Tbl.Count := M.Tbl.Count - 1;
            return;
         end if;
         Prev := Cur;
         Cur := Cur.Next;
      end loop;
   end Exclude;

   procedure Delete (M : in out Map; Key : Key_Type) is
   begin
      if not Contains (M, Key) then
         raise Constraint_Error;
      end if;
      Exclude (M, Key);
   end Delete;

   procedure Clear (M : in out Map) is
   begin
      M.Tbl := null;
   end Clear;

   procedure Copy_Map (Target : out Map; Source : Map) is
      Res : Map;
      C   : Cursor := First (Source);
   begin
      while Has_Element (C) loop
         Include (Res, Key (C), Element (C));
         Next (C);
      end loop;
      Target := Res;
   end Copy_Map;

   function Current_Rev (M : Map) return Natural is
   begin
      if M.Tbl = null then
         return 0;
      end if;
      return M.Tbl.Cur_Rev;
   end Current_Rev;

   procedure Copy_Since_Rev (Target : out Map; Source : Map; Since_Rev : Natural) is
      Res : Map;
      C   : Cursor := First (Source);
   begin
      while Has_Element (C) loop
         if C.Node.Rev > Since_Rev then
            Include (Res, Key (C), Element (C));
         end if;
         Next (C);
      end loop;
      Target := Res;
   end Copy_Since_Rev;

   function In_Added (List : Added_Key_Acc; K : Key_Type) return Boolean is
      N : Added_Key_Acc := List;
   begin
      while N /= null loop
         if Equivalent_Keys (N.K, K) then
            return True;
         end if;
         N := N.Next;
      end loop;
      return False;
   end In_Added;

   procedure Apply_Overlay (Target : in out Map; Src : Map; S : in out Overlay_State) is
      Cur : Cursor;
      K   : Key_Type;
   begin
      if Src.Tbl = null or else Src.Tbl.Count = 0 or else Target.Tbl = Src.Tbl then
         return;
      end if;
      Cur := First (Src);
      while Has_Element (Cur) loop
         K := Key (Cur);
         if not Contains (S.Saved, K) and then not In_Added (S.Added, K) then
            if Contains (Target, K) then
               Include (S.Saved, K, Element (Target, K));
            else
               S.Added := new Added_Key_Node'(K => K, Next => S.Added);
            end if;
         end if;
         Include (Target, K, Element (Cur));
         Next (Cur);
      end loop;
   end Apply_Overlay;

   procedure Restore_Overlay (Target : in out Map; S : Overlay_State) is
      AN  : Added_Key_Acc := S.Added;
      Cur : Cursor := First (S.Saved);
   begin
      while AN /= null loop
         Exclude (Target, AN.K);
         AN := AN.Next;
      end loop;
      while Has_Element (Cur) loop
         Include (Target, Key (Cur), Element (Cur));
         Next (Cur);
      end loop;
   end Restore_Overlay;

end A83_Hash_Maps;
