-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause

package body A83_Strings is

   function Next_Cap (Need : Positive) return Positive is
      C : Positive := 32;
   begin
      while C < Need loop
         if C > Positive'Last / 2 then
            return Need;
         end if;
         C := C * 2;
      end loop;
      return C;
   end Next_Cap;

   function To_Unbounded_String (S : String) return Unbounded_String is
      B : Str_Buf_Acc;
      C : Positive;
   begin
      if S'Length = 0 then
         return Null_Unbounded_String;
      end if;
      C := Next_Cap (S'Length);
      B := new Str_Buf (C);
      B.Used := S'Length;
      B.Data (1 .. S'Length) := S;
      return (Buf => B, Len => S'Length);
   end To_Unbounded_String;

   function To_String (U : Unbounded_String) return String is
   begin
      if U.Len = 0 or else U.Buf = null then
         return "";
      end if;
      return U.Buf.Data (1 .. U.Len);
   end To_String;

   function Length (U : Unbounded_String) return Natural is
   begin
      return U.Len;
   end Length;

   procedure Append (Source : in out Unbounded_String; New_Item : String) is
      Add_Len : constant Natural := New_Item'Length;
      New_Len : Natural;
      New_Cap : Positive;
      New_Buf : Str_Buf_Acc;
   begin
      if Add_Len = 0 then
         return;
      end if;
      New_Len := Source.Len + Add_Len;
      if Source.Buf /= null
        and then Source.Buf.Used = Source.Len
        and then New_Len <= Source.Buf.Cap
      then
         Source.Buf.Data (Source.Len + 1 .. New_Len) := New_Item;
         Source.Buf.Used := New_Len;
         Source.Len := New_Len;
      else
         New_Cap := Next_Cap (New_Len);
         New_Buf := new Str_Buf (New_Cap);
         if Source.Len > 0 and then Source.Buf /= null then
            New_Buf.Data (1 .. Source.Len) := Source.Buf.Data (1 .. Source.Len);
         end if;
         New_Buf.Data (Source.Len + 1 .. New_Len) := New_Item;
         New_Buf.Used := New_Len;
         Source.Buf := New_Buf;
         Source.Len := New_Len;
      end if;
   end Append;

   procedure Append (Source : in out Unbounded_String; New_Item : Character) is
      S : constant String (1 .. 1) := (1 => New_Item);
   begin
      Append (Source, S);
   end Append;

   procedure Append (Source : in out Unbounded_String; New_Item : Unbounded_String) is
   begin
      if New_Item.Len > 0 and then New_Item.Buf /= null then
         Append (Source, New_Item.Buf.Data (1 .. New_Item.Len));
      end if;
   end Append;

   function Element (Source : Unbounded_String; Index : Positive) return Character is
   begin
      if Index > Source.Len or else Source.Buf = null then
         raise Constraint_Error;
      end if;
      return Source.Buf.Data (Index);
   end Element;

   function Slice (Source : Unbounded_String; Low : Positive; High : Natural) return String is
   begin
      if Low > High then
         return "";
      end if;
      if High > Source.Len or else Source.Buf = null then
         raise Constraint_Error;
      end if;
      return Source.Buf.Data (Low .. High);
   end Slice;

   function "&" (Left, Right : Unbounded_String) return Unbounded_String is
      Res : Unbounded_String;
   begin
      if Left.Len = 0 then
         return Right;
      elsif Right.Len = 0 then
         return Left;
      end if;
      Res := To_Unbounded_String (To_String (Left) & To_String (Right));
      return Res;
   end "&";

   function "&" (Left : Unbounded_String; Right : String) return Unbounded_String is
   begin
      if Right'Length = 0 then
         return Left;
      elsif Left.Len = 0 then
         return To_Unbounded_String (Right);
      end if;
      return To_Unbounded_String (To_String (Left) & Right);
   end "&";

   function "&" (Left : String; Right : Unbounded_String) return Unbounded_String is
   begin
      if Left'Length = 0 then
         return Right;
      elsif Right.Len = 0 then
         return To_Unbounded_String (Left);
      end if;
      return To_Unbounded_String (Left & To_String (Right));
   end "&";

   function "&" (Left : Unbounded_String; Right : Character) return Unbounded_String is
      S : constant String (1 .. 1) := (1 => Right);
   begin
      return Left & S;
   end "&";

   function "&" (Left : Character; Right : Unbounded_String) return Unbounded_String is
      S : constant String (1 .. 1) := (1 => Left);
   begin
      return S & Right;
   end "&";

   function Eq (Left, Right : Unbounded_String) return Boolean is
   begin
      if Left.Len /= Right.Len then
         return False;
      end if;
      if Left.Len = 0 then
         return True;
      end if;
      return Left.Buf.Data (1 .. Left.Len) = Right.Buf.Data (1 .. Right.Len);
   end Eq;

   function Eq (Left : Unbounded_String; Right : String) return Boolean is
   begin
      if Left.Len /= Right'Length then
         return False;
      end if;
      if Left.Len = 0 then
         return True;
      end if;
      return Left.Buf.Data (1 .. Left.Len) = Right;
   end Eq;

   function Eq (Left : String; Right : Unbounded_String) return Boolean is
   begin
      return Eq (Right, Left);
   end Eq;

   function Lt (Left, Right : Unbounded_String) return Boolean is
   begin
      return To_String (Left) < To_String (Right);
   end Lt;

   function Hash_Str (S : String) return Natural is
      H : Long_Integer := 5381;
   begin
      for I in S'Range loop
         H := (H * 33 + Long_Integer (Character'Pos (S (I)))) mod 2_147_483_647;
      end loop;
      return Natural (H);
   end Hash_Str;

   function Hash_UString (U : Unbounded_String) return Natural is
   begin
      if U.Len = 0 or else U.Buf = null then
         return 5381;
      end if;
      return Hash_Str (U.Buf.Data (1 .. U.Len));
   end Hash_UString;

   function Index
     (Source   : String;
      Pattern  : String;
      From     : Natural  := 0;
      Backward : Boolean  := False) return Natural
   is
      PL : constant Natural := Pattern'Length;
      Start_Pos : Integer;
      Last_Start : Integer;
   begin
      if PL = 0 or else Source'Length < PL then
         return 0;
      end if;
      if not Backward then
         if From = 0 or else Integer (From) < Source'First then
            Start_Pos := Source'First;
         else
            Start_Pos := Integer (From);
         end if;
         Last_Start := Source'Last - PL + 1;
         if Start_Pos > Last_Start then
            return 0;
         end if;
         for I in Start_Pos .. Last_Start loop
            if Source (I .. I + PL - 1) = Pattern then
               return Natural (I);
            end if;
         end loop;
         return 0;
      else
         Start_Pos := Source'Last - PL + 1;
         if From > 0 and then Integer (From) - PL + 1 < Start_Pos then
            Start_Pos := Integer (From) - PL + 1;
         end if;
         if Start_Pos < Source'First then
            return 0;
         end if;
         for I in reverse Source'First .. Start_Pos loop
            if Source (I .. I + PL - 1) = Pattern then
               return Natural (I);
            end if;
         end loop;
         return 0;
      end if;
   end Index;

   function Trim_Left (Source : String) return String is
      F : Integer := Source'First;
   begin
      while F <= Source'Last and then Source (F) = ' ' loop
         F := F + 1;
      end loop;
      if F > Source'Last then
         return "";
      end if;
      return Source (F .. Source'Last);
   end Trim_Left;

   function Trim_Right (Source : String) return String is
      L : Integer := Source'Last;
   begin
      while L >= Source'First and then Source (L) = ' ' loop
         L := L - 1;
      end loop;
      if L < Source'First then
         return "";
      end if;
      return Source (Source'First .. L);
   end Trim_Right;

   function Trim (Source : String) return String is
      F : Integer := Source'First;
      L : Integer := Source'Last;
   begin
      while F <= L and then Source (F) = ' ' loop
         F := F + 1;
      end loop;
      while L >= F and then Source (L) = ' ' loop
         L := L - 1;
      end loop;
      if F > L then
         return "";
      end if;
      return Source (F .. L);
   end Trim;

   function Count_Occ (Source : String; Pattern : String) return Natural is
      PL  : constant Natural := Pattern'Length;
      Cnt : Natural := 0;
      I   : Integer := Source'First;
   begin
      if PL = 0 or else Source'Length < PL then
         return 0;
      end if;
      while I <= Source'Last - PL + 1 loop
         if Source (I .. I + PL - 1) = Pattern then
            Cnt := Cnt + 1;
            I := I + PL;
         else
            I := I + 1;
         end if;
      end loop;
      return Cnt;
   end Count_Occ;

   function Head (Source : String; Count : Natural; Pad : Character := ' ') return String is
      Res : String (1 .. Count) := (others => Pad);
      N   : Natural := Count;
   begin
      if Source'Length < N then
         N := Source'Length;
      end if;
      if N > 0 then
         Res (1 .. N) := Source (Source'First .. Source'First + N - 1);
      end if;
      return Res;
   end Head;

   function Tail (Source : String; Count : Natural; Pad : Character := ' ') return String is
      Res : String (1 .. Count) := (others => Pad);
      N   : Natural := Count;
   begin
      if Source'Length < N then
         N := Source'Length;
      end if;
      if N > 0 then
         Res (Count - N + 1 .. Count) := Source (Source'Last - N + 1 .. Source'Last);
      end if;
      return Res;
   end Tail;

   function To_Lower (C : Character) return Character is
   begin
      if C >= 'A' and then C <= 'Z' then
         return Character'Val (Character'Pos (C) + 32);
      end if;
      return C;
   end To_Lower;

   function To_Lower (S : String) return String is
      Res : String (1 .. S'Length);
   begin
      for I in 1 .. S'Length loop
         Res (I) := To_Lower (S (S'First + I - 1));
      end loop;
      return Res;
   end To_Lower;

   function To_Upper (C : Character) return Character is
   begin
      if C >= 'a' and then C <= 'z' then
         return Character'Val (Character'Pos (C) - 32);
      end if;
      return C;
   end To_Upper;

   function To_Upper (S : String) return String is
      Res : String (1 .. S'Length);
   begin
      for I in 1 .. S'Length loop
         Res (I) := To_Upper (S (S'First + I - 1));
      end loop;
      return Res;
   end To_Upper;

   function Starts_With (S : String; Prefix : String) return Boolean is
   begin
      if Prefix'Length = 0 then
         return True;
      end if;
      if S'Length < Prefix'Length then
         return False;
      end if;
      return S (S'First .. S'First + Prefix'Length - 1) = Prefix;
   end Starts_With;

   function Ends_With (S : String; Suffix : String) return Boolean is
   begin
      if Suffix'Length = 0 then
         return True;
      end if;
      if S'Length < Suffix'Length then
         return False;
      end if;
      return S (S'Last - Suffix'Length + 1 .. S'Last) = Suffix;
   end Ends_With;

   function Sel_Str (Cond : Boolean; T, F : String) return String is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Str;

   function Sel_UStr (Cond : Boolean; T, F : Unbounded_String) return Unbounded_String is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_UStr;

   function Sel_Int (Cond : Boolean; T, F : Integer) return Integer is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Int;

   function Sel_I64 (Cond : Boolean; T, F : Long_Integer) return Long_Integer is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_I64;

   function Sel_Bool (Cond : Boolean; T, F : Boolean) return Boolean is
   begin
      if Cond then
         return T;
      else
         return F;
      end if;
   end Sel_Bool;

end A83_Strings;
