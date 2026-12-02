-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- ISO/IEC 15291:1999 (ASIS 2.0) Asis.Text implementation.

with Ada.Strings.Fixed;
with Ada.Strings.Wide_Unbounded;
with Asis.Errors;
with Asis.Exceptions;
with Asis.Implementation;
with Asis.Store;

package body Asis.Text is

   use A95_Ids;
   use Asis.Errors;
   use Asis.Exceptions;
   use Asis.Store;

   -- =========================================================================
   -- Internal Helpers
   -- =========================================================================

   procedure Raise_Inappropriate_Line (Msg : String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Value_Error,
         Diagnosis => To_Wide (Msg));
      raise ASIS_Inappropriate_Line;
   end Raise_Inappropriate_Line;

   procedure Raise_Inappropriate_Line_Number (Msg : String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Value_Error,
         Diagnosis => To_Wide (Msg));
      raise ASIS_Inappropriate_Line_Number;
   end Raise_Inappropriate_Line_Number;

   procedure Raise_Text_Error (Msg : String) is
   begin
      Asis.Implementation.Set_Status
        (Status    => Text_Error,
         Diagnosis => To_Wide (Msg));
      raise ASIS_Failed;
   end Raise_Text_Error;

   function Resolve_Unit (Element : Asis.Element) return Unit_Id is
      N : constant Node_Id := Elem_Node (Element);
      U : Unit_Id := Elem_Unit (Element);
   begin
      if U = Nil_Unit_Id and then Node_Valid (N) then
         U := Get_Node (N).Unit;
      end if;
      return U;
   end Resolve_Unit;

   function Trim_Img (S : String) return String is
   begin
      return Ada.Strings.Fixed.Trim (S, Ada.Strings.Both);
   end Trim_Img;

   --  Returns the 1-based index of the first '-' of an Ada comment ("--")
   --  outside string literals and character literals, or 0 if no comment.
   function Find_Comment_Start (S : Program_Text) return Natural is
      I         : Natural := S'First;
      In_String : Boolean := False;
   begin
      while I <= S'Last loop
         if In_String then
            if S (I) = '"' then
               In_String := False;
            end if;
            I := I + 1;
         else
            if S (I) = '"' then
               In_String := True;
               I := I + 1;
            elsif S (I) = '''
              and then I + 2 <= S'Last
              and then S (I + 1) = '"'
              and then S (I + 2) = '''
            then
               --  Character literal '"' does not open a string literal.
               I := I + 3;
            elsif S (I) = '-'
              and then I + 1 <= S'Last
              and then S (I + 1) = '-'
            then
               return I;
            else
               I := I + 1;
            end if;
         end if;
      end loop;
      return 0;
   end Find_Comment_Start;

   -- =========================================================================
   -- 20.8 First_Line_Number
   -- =========================================================================

   function First_Line_Number (Element : in Asis.Element)
                               return Line_Number
   is
   begin
      if not Is_Text_Available (Element) then
         return 0;
      end if;
      return Element_Span (Element).First_Line;
   end First_Line_Number;

   -- =========================================================================
   -- 20.9 Last_Line_Number
   -- =========================================================================

   function Last_Line_Number (Element : in Asis.Element)
                              return Line_Number
   is
   begin
      if not Is_Text_Available (Element) then
         return 0;
      end if;
      return Element_Span (Element).Last_Line;
   end Last_Line_Number;

   -- =========================================================================
   -- 20.10 Element_Span
   -- =========================================================================

   function Element_Span (Element : in Asis.Element) return Span is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if not Is_Text_Available (Element) then
         return Nil_Span;
      end if;

      declare
         S : constant Source_Span := Get_Node (N).Span;
      begin
         if S.First_Line = 0
           or else S.Last_Line = 0
           or else S.First_Col = 0
           or else S.Last_Line < S.First_Line
           or else (S.First_Line = S.Last_Line
                    and then S.Last_Col < S.First_Col)
         then
            return Nil_Span;
         end if;

         return
           (First_Line   => Line_Number_Positive (S.First_Line),
            First_Column => Character_Position_Positive (S.First_Col),
            Last_Line    => Line_Number (S.Last_Line),
            Last_Column  => Character_Position (S.Last_Col));
      end;
   end Element_Span;

   -- =========================================================================
   -- 20.11 Compilation_Unit_Span
   -- =========================================================================

   function Compilation_Unit_Span (Element : in Asis.Element) return Span is
      U : constant Unit_Id := Resolve_Unit (Element);
   begin
      if U = Nil_Unit_Id or else not Unit_Valid (U) then
         return Nil_Span;
      end if;

      declare
         Count : constant Natural := Unit_Line_Count (U);
         URec  : constant Unit_Rec := Get_Unit (U);
         Found : Boolean := False;
         Lo_L  : Natural := 0;
         Lo_C  : Natural := 0;
         Hi_L  : Natural := 0;
         Hi_C  : Natural := 0;

         procedure Merge_Node_Span (N : Node_Id) is
            S : Source_Span;
         begin
            if not Node_Valid (N) then
               return;
            end if;
            if Get_Node (N).Unit /= Nil_Unit_Id
              and then Get_Node (N).Unit /= U
            then
               return;
            end if;
            S := Get_Node (N).Span;
            if S.First_Line < 1
              or else S.Last_Line < S.First_Line
              or else S.Last_Line > Count
              or else S.First_Col < 1
              or else (S.First_Line = S.Last_Line
                       and then S.Last_Col < S.First_Col)
            then
               return;
            end if;

            if not Found then
               Found := True;
               Lo_L  := S.First_Line;
               Lo_C  := S.First_Col;
               Hi_L  := S.Last_Line;
               Hi_C  := S.Last_Col;
            else
               if S.First_Line < Lo_L
                 or else (S.First_Line = Lo_L and then S.First_Col < Lo_C)
               then
                  Lo_L := S.First_Line;
                  Lo_C := S.First_Col;
               end if;
               if S.Last_Line > Hi_L
                 or else (S.Last_Line = Hi_L and then S.Last_Col > Hi_C)
               then
                  Hi_L := S.Last_Line;
                  Hi_C := S.Last_Col;
               end if;
            end if;
         end Merge_Node_Span;

         procedure Merge_Slice_Spans (Slice : List_Slice) is
         begin
            for I in 1 .. List_Length (Slice) loop
               Merge_Node_Span (List_Item (Slice, I));
            end loop;
         end Merge_Slice_Spans;
      begin
         if Count = 0 then
            return Nil_Span;
         end if;

         Merge_Slice_Spans (URec.Context_Clauses);
         Merge_Node_Span   (URec.Unit_Decl);
         Merge_Slice_Spans (URec.Comp_Pragmas);

         if Found then
            return
              (First_Line   => Line_Number_Positive (Lo_L),
               First_Column => Character_Position_Positive (Lo_C),
               Last_Line    => Line_Number (Hi_L),
               Last_Column  => Character_Position (Hi_C));
         end if;

         declare
            Last_Len : constant Natural := Get_Unit_Line (U, Count)'Length;
         begin
            return
              (First_Line   => 1,
               First_Column => 1,
               Last_Line    => Line_Number (Count),
               Last_Column  => Character_Position (Last_Len));
         end;
      end;
   end Compilation_Unit_Span;

   -- =========================================================================
   -- 20.12 Compilation_Span
   -- =========================================================================

   function Compilation_Span (Element : in Asis.Element) return Span is
      U : constant Unit_Id := Resolve_Unit (Element);
   begin
      if not Is_Text_Available (Element) then
         return Nil_Span;
      end if;
      if U = Nil_Unit_Id or else not Unit_Valid (U) then
         return Nil_Span;
      end if;

      declare
         Count : constant Natural := Unit_Line_Count (U);
      begin
         if Count = 0 then
            return Nil_Span;
         end if;

         declare
            Last_Len : constant Natural := Get_Unit_Line (U, Count)'Length;
         begin
            return
              (First_Line   => 1,
               First_Column => 1,
               Last_Line    => Line_Number (Count),
               Last_Column  => Character_Position (Last_Len));
         end;
      end;
   end Compilation_Span;

   -- =========================================================================
   -- 20.13 - 20.15 Is_Nil
   -- =========================================================================

   function Is_Nil (Right : in Line) return Boolean is
   begin
      return Right.Line_Num = 0 or else Right.Unit = Nil_Unit_Id;
   end Is_Nil;

   function Is_Nil (Right : in Line_List) return Boolean is
   begin
      return Right'Length = 0;
   end Is_Nil;

   function Is_Nil (Right : in Span) return Boolean is
   begin
      return Right.Last_Line = 0
        or else Right.Last_Line < Right.First_Line
        or else (Right.First_Line = Right.Last_Line
                 and then Right.Last_Column < Right.First_Column);
   end Is_Nil;

   -- =========================================================================
   -- 20.16 - 20.17 Is_Equal / Is_Identical
   -- =========================================================================

   function Is_Equal
     (Left  : in Line;
      Right : in Line) return Boolean
   is
   begin
      if Is_Nil (Left) and then Is_Nil (Right) then
         return True;
      elsif Is_Nil (Left) or else Is_Nil (Right) then
         return False;
      end if;

      return Left.Unit = Right.Unit
        and then Left.Line_Num = Right.Line_Num
        and then Left.Col_Lo = Right.Col_Lo
        and then Left.Col_Hi = Right.Col_Hi;
   end Is_Equal;

   function Is_Identical
     (Left  : in Line;
      Right : in Line) return Boolean
   is
   begin
      if Is_Nil (Left) and then Is_Nil (Right) then
         return True;
      end if;
      return Is_Equal (Left, Right) and then Left.Ctx = Right.Ctx;
   end Is_Identical;

   -- =========================================================================
   -- 20.18 Length
   -- =========================================================================

   function Length (The_Line : in Line) return Character_Position is
   begin
      if Is_Nil (The_Line) then
         Raise_Inappropriate_Line ("Asis.Text.Length: Nil_Line");
      end if;

      if not Unit_Valid (The_Line.Unit)
        or else Natural (The_Line.Line_Num) > Unit_Line_Count (The_Line.Unit)
      then
         Raise_Text_Error ("Asis.Text.Length: compilation text unavailable");
      end if;

      declare
         Src_Len : constant Natural :=
           Get_Unit_Line (The_Line.Unit, Positive (The_Line.Line_Num))'Length;
         Hi      : constant Natural :=
           Natural'Min (Natural (The_Line.Col_Hi), Src_Len);
      begin
         if Hi = 0
           or else The_Line.Col_Lo = 0
           or else Natural (The_Line.Col_Lo) > Hi
         then
            return 0;
         end if;
         return Character_Position (Hi);
      end;
   end Length;

   -- =========================================================================
   -- 20.19 - 20.21 Lines
   -- =========================================================================

   function Lines (Element : in Asis.Element) return Line_List is
      Sp : constant Span := Element_Span (Element);
   begin
      if Is_Nil (Sp) then
         return Nil_Line_List;
      end if;
      return Lines (Element, Sp);
   end Lines;

   function Lines
     (Element  : in Asis.Element;
      The_Span : in Span) return Line_List
   is
      U   : constant Unit_Id := Resolve_Unit (Element);
      Ctx : constant Context_Id := Elem_Ctx (Element);
   begin
      if Is_Nil (The_Span) then
         Raise_Inappropriate_Line_Number ("Asis.Text.Lines: Nil_Span");
      end if;

      if U = Nil_Unit_Id or else not Unit_Valid (U) then
         return Nil_Line_List;
      end if;

      declare
         Count : constant Natural := Unit_Line_Count (U);
      begin
         if Count = 0 then
            return Nil_Line_List;
         end if;

         if Natural (The_Span.First_Line) > Count
           or else Natural (The_Span.Last_Line) > Count
         then
            Raise_Inappropriate_Line_Number
              ("Asis.Text.Lines: span line number out of range");
         end if;

         declare
            Result : Line_List (The_Span.First_Line .. The_Span.Last_Line);
         begin
            for L in Result'Range loop
               declare
                  Src_Len : constant Natural :=
                    Get_Unit_Line (U, Positive (L))'Length;
                  Lo      : constant Character_Position :=
                    (if L = The_Span.First_Line
                     then The_Span.First_Column else 1);
                  Hi      : Character_Position :=
                    (if L = The_Span.Last_Line
                     then Character_Position
                       (Natural'Min (Natural (The_Span.Last_Column), Src_Len))
                     else Character_Position (Src_Len));
               begin
                  if Hi < Lo then
                     Hi := 0;
                  end if;
                  Result (L) :=
                    (Ctx      => Ctx,
                     Unit     => U,
                     Line_Num => L,
                     Col_Lo   => Lo,
                     Col_Hi   => Hi);
               end;
            end loop;
            return Result;
         end;
      end;
   end Lines;

   function Lines
     (Element    : in Asis.Element;
      First_Line : in Line_Number_Positive;
      Last_Line  : in Line_Number) return Line_List
   is
      U   : constant Unit_Id := Resolve_Unit (Element);
      Ctx : constant Context_Id := Elem_Ctx (Element);
   begin
      if Last_Line = 0 or else Last_Line < First_Line then
         Raise_Inappropriate_Line_Number
           ("Asis.Text.Lines: invalid line number range");
      end if;

      if U = Nil_Unit_Id or else not Unit_Valid (U) then
         return Nil_Line_List;
      end if;

      declare
         Count : constant Natural := Unit_Line_Count (U);
      begin
         if Count = 0 then
            return Nil_Line_List;
         end if;

         if Natural (First_Line) > Count
           or else Natural (Last_Line) > Count
         then
            Raise_Inappropriate_Line_Number
              ("Asis.Text.Lines: line number out of range");
         end if;

         declare
            Result : Line_List (First_Line .. Last_Line);
         begin
            for L in Result'Range loop
               declare
                  Src_Len : constant Natural :=
                    Get_Unit_Line (U, Positive (L))'Length;
               begin
                  Result (L) :=
                    (Ctx      => Ctx,
                     Unit     => U,
                     Line_Num => L,
                     Col_Lo   => 1,
                     Col_Hi   => Character_Position (Src_Len));
               end;
            end loop;
            return Result;
         end;
      end;
   end Lines;

   -- =========================================================================
   -- 20.22 Delimiter_Image
   -- =========================================================================

   function Delimiter_Image return Wide_String is
   begin
      return (1 => Wide_Character'Val (Character'Pos (ASCII.LF)));
   end Delimiter_Image;

   -- =========================================================================
   -- 20.23 Element_Image
   -- =========================================================================

   function Element_Image (Element : in Asis.Element) return Program_Text is
      use Ada.Strings.Wide_Unbounded;
   begin
      if not Is_Text_Available (Element) then
         return "";
      end if;

      declare
         Ls  : constant Line_List := Lines (Element);
         Buf : Unbounded_Wide_String;
         Del : constant Wide_String := Delimiter_Image;
      begin
         if Ls'Length = 0 then
            return "";
         end if;

         for I in Ls'Range loop
            if I > Ls'First then
               Append (Buf, Del);
            end if;
            Append (Buf, Line_Image (Ls (I)));
         end loop;

         return To_Wide_String (Buf);
      end;
   end Element_Image;

   -- =========================================================================
   -- 20.24 Line_Image
   -- =========================================================================

   function Line_Image (The_Line : in Line) return Program_Text is
   begin
      if Is_Nil (The_Line) then
         Raise_Inappropriate_Line ("Asis.Text.Line_Image: Nil_Line");
      end if;

      if not Unit_Valid (The_Line.Unit)
        or else Natural (The_Line.Line_Num) > Unit_Line_Count (The_Line.Unit)
      then
         Raise_Text_Error
           ("Asis.Text.Line_Image: compilation text unavailable");
      end if;

      declare
         Src : constant String :=
           Get_Unit_Line (The_Line.Unit, Positive (The_Line.Line_Num));
         Hi  : constant Natural :=
           Natural'Min (Natural (The_Line.Col_Hi), Src'Length);
         Lo  : constant Natural := Natural (The_Line.Col_Lo);
      begin
         if Hi = 0 or else Lo = 0 or else Lo > Hi then
            return "";
         end if;

         declare
            Res : Program_Text (1 .. Hi) := (others => ' ');
         begin
            for Col in Lo .. Hi loop
               Res (Col) :=
                 Wide_Character'Val
                   (Character'Pos (Src (Src'First - 1 + Col)));
            end loop;
            return Res;
         end;
      end;
   end Line_Image;

   -- =========================================================================
   -- 20.25 Non_Comment_Image
   -- =========================================================================

   function Non_Comment_Image (The_Line : in Line) return Program_Text is
      Img : constant Program_Text := Line_Image (The_Line);
      Pos : constant Natural := Find_Comment_Start (Img);
   begin
      if Pos = 0 then
         return Img;
      end if;
      return Img (Img'First .. Pos - 1);
   end Non_Comment_Image;

   -- =========================================================================
   -- 20.26 Comment_Image
   -- =========================================================================

   function Comment_Image (The_Line : in Line) return Program_Text is
      Img : constant Program_Text := Line_Image (The_Line);
      Pos : constant Natural := Find_Comment_Start (Img);
   begin
      if Pos = 0 then
         return "";
      end if;

      declare
         Res : Program_Text (1 .. Img'Length) := (others => ' ');
      begin
         Res (Pos .. Img'Last) := Img (Pos .. Img'Last);
         return Res;
      end;
   end Comment_Image;

   -- =========================================================================
   -- 20.27 Is_Text_Available
   -- =========================================================================

   function Is_Text_Available (Element : in Asis.Element) return Boolean is
      N : constant Node_Id := Elem_Node (Element);
   begin
      if N = Nil_Node_Id or else not Node_Valid (N) then
         return False;
      end if;

      declare
         Rec : constant Node_Rec := Get_Node (N);
         U   : constant Unit_Id := Resolve_Unit (Element);
      begin
         if Rec.Is_Part_Of_Implicit or else Rec.Is_Part_Of_Instance then
            return False;
         end if;

         if U = Nil_Unit_Id or else not Unit_Valid (U) then
            return False;
         end if;

         declare
            Count : constant Natural := Unit_Line_Count (U);
            S     : constant Source_Span := Rec.Span;
         begin
            if Count = 0 then
               return False;
            end if;

            return S.First_Line >= 1
              and then S.Last_Line >= S.First_Line
              and then S.Last_Line <= Count
              and then S.First_Col >= 1
              and then (S.Last_Line > S.First_Line
                        or else S.Last_Col >= S.First_Col);
         end;
      end;
   end Is_Text_Available;

   -- =========================================================================
   -- 20.28 Debug_Image
   -- =========================================================================

   function Debug_Image (The_Line : in Line) return Wide_String is
   begin
      if Is_Nil (The_Line) then
         return "Nil_Line";
      end if;

      return To_Wide
        ("Line[unit=" & Trim_Img (Unit_Id'Image (The_Line.Unit)) &
         " line=" & Trim_Img (Line_Number'Image (The_Line.Line_Num)) &
         " cols=" & Trim_Img (Character_Position'Image (The_Line.Col_Lo)) &
         ".." & Trim_Img (Character_Position'Image (The_Line.Col_Hi)) & "]");
   end Debug_Image;

end Asis.Text;
