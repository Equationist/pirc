-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Complete Ada 95 (ISO/IEC 8652:1995 Chapter 2) lexical analyzer.
-- Supports ISO 8859-1 Latin-1 identifiers, all 69 Ada 95 reserved words,
-- decimal and based numeric literals, string and character literals with
-- exact tick-vs-character-literal disambiguation, and source line tracking.

with Ada.IO_Exceptions;
with Ada.Streams;
with Ada.Streams.Stream_IO;

package body A95_Lexer is

   -- =========================================================================
   -- Character Classification (ISO 8859-1 / Ada 95 RM 2.1)
   -- =========================================================================

   function Is_Letter (C : Character) return Boolean is
      P : constant Natural := Character'Pos (C);
   begin
      return (C in 'A' .. 'Z')
        or else (C in 'a' .. 'z')
        or else (P in 16#C0# .. 16#D6#)
        or else (P in 16#D8# .. 16#F6#)
        or else (P in 16#F8# .. 16#FF#);
   end Is_Letter;

   function Is_Digit (C : Character) return Boolean is
   begin
      return C in '0' .. '9';
   end Is_Digit;

   function Hex_Digit_Val (C : Character) return Integer is
   begin
      case C is
         when '0' .. '9' =>
            return Character'Pos (C) - Character'Pos ('0');
         when 'A' .. 'F' =>
            return 10 + Character'Pos (C) - Character'Pos ('A');
         when 'a' .. 'f' =>
            return 10 + Character'Pos (C) - Character'Pos ('a');
         when others =>
            return -1;
      end case;
   end Hex_Digit_Val;

   function Is_Graphic (C : Character) return Boolean is
      P : constant Natural := Character'Pos (C);
   begin
      return (P in 16#20# .. 16#7E#) or else (P in 16#A0# .. 16#FF#);
   end Is_Graphic;

   -- RM 2.1(13), 2.2(3): CR, LF, VT (16#0B#), and FF (16#0C#) are end-of-line
   -- format effectors.
   function Is_Line_Terminator (C : Character) return Boolean is
   begin
      return C = ASCII.LF
        or else C = ASCII.CR
        or else C = ASCII.VT
        or else C = ASCII.FF;
   end Is_Line_Terminator;

   function To_Lower_Char (C : Character) return Character is
      P : constant Natural := Character'Pos (C);
   begin
      if C in 'A' .. 'Z' then
         return Character'Val (P + 32);
      elsif (P in 16#C0# .. 16#D6#) or else (P in 16#D8# .. 16#DE#) then
         return Character'Val (P + 32);
      else
         return C;
      end if;
   end To_Lower_Char;

   function To_Lower_Latin1 (S : String) return String is
      Res : String (S'Range);
   begin
      for I in S'Range loop
         Res (I) := To_Lower_Char (S (I));
      end loop;
      return Res;
   end To_Lower_Latin1;

   -- =========================================================================
   -- 69 Ada 95 Reserved Words (RM 2.9)
   -- =========================================================================

   function Lookup_Keyword (Lower : String) return Token_Kind is
   begin
      if Lower'Length = 0 then
         return Tok_Ident;
      end if;

      case Lower (Lower'First) is
         when 'a' =>
            if Lower = "abort" then
               return Tok_Abort;
            elsif Lower = "abs" then
               return Tok_Abs;
            elsif Lower = "abstract" then
               return Tok_Abstract;
            elsif Lower = "accept" then
               return Tok_Accept;
            elsif Lower = "access" then
               return Tok_Access;
            elsif Lower = "aliased" then
               return Tok_Aliased;
            elsif Lower = "all" then
               return Tok_All;
            elsif Lower = "and" then
               return Tok_And;
            elsif Lower = "array" then
               return Tok_Array;
            elsif Lower = "at" then
               return Tok_At;
            end if;

         when 'b' =>
            if Lower = "begin" then
               return Tok_Begin;
            elsif Lower = "body" then
               return Tok_Body;
            end if;

         when 'c' =>
            if Lower = "case" then
               return Tok_Case;
            elsif Lower = "constant" then
               return Tok_Constant;
            end if;

         when 'd' =>
            if Lower = "declare" then
               return Tok_Declare;
            elsif Lower = "delay" then
               return Tok_Delay;
            elsif Lower = "delta" then
               return Tok_Delta;
            elsif Lower = "digits" then
               return Tok_Digits;
            elsif Lower = "do" then
               return Tok_Do;
            end if;

         when 'e' =>
            if Lower = "else" then
               return Tok_Else;
            elsif Lower = "elsif" then
               return Tok_Elsif;
            elsif Lower = "end" then
               return Tok_End;
            elsif Lower = "entry" then
               return Tok_Entry;
            elsif Lower = "exception" then
               return Tok_Exception;
            elsif Lower = "exit" then
               return Tok_Exit;
            end if;

         when 'f' =>
            if Lower = "for" then
               return Tok_For;
            elsif Lower = "function" then
               return Tok_Function;
            end if;

         when 'g' =>
            if Lower = "generic" then
               return Tok_Generic;
            elsif Lower = "goto" then
               return Tok_Goto;
            end if;

         when 'i' =>
            if Lower = "if" then
               return Tok_If;
            elsif Lower = "in" then
               return Tok_In;
            elsif Lower = "is" then
               return Tok_Is;
            end if;

         when 'l' =>
            if Lower = "limited" then
               return Tok_Limited;
            elsif Lower = "loop" then
               return Tok_Loop;
            end if;

         when 'm' =>
            if Lower = "mod" then
               return Tok_Mod;
            end if;

         when 'n' =>
            if Lower = "new" then
               return Tok_New;
            elsif Lower = "not" then
               return Tok_Not;
            elsif Lower = "null" then
               return Tok_Null;
            end if;

         when 'o' =>
            if Lower = "of" then
               return Tok_Of;
            elsif Lower = "or" then
               return Tok_Or;
            elsif Lower = "others" then
               return Tok_Others;
            elsif Lower = "out" then
               return Tok_Out;
            end if;

         when 'p' =>
            if Lower = "package" then
               return Tok_Package;
            elsif Lower = "pragma" then
               return Tok_Pragma;
            elsif Lower = "private" then
               return Tok_Private;
            elsif Lower = "procedure" then
               return Tok_Procedure;
            elsif Lower = "protected" then
               return Tok_Protected;
            end if;

         when 'r' =>
            if Lower = "raise" then
               return Tok_Raise;
            elsif Lower = "range" then
               return Tok_Range;
            elsif Lower = "record" then
               return Tok_Record;
            elsif Lower = "rem" then
               return Tok_Rem;
            elsif Lower = "renames" then
               return Tok_Renames;
            elsif Lower = "requeue" then
               return Tok_Requeue;
            elsif Lower = "return" then
               return Tok_Return;
            elsif Lower = "reverse" then
               return Tok_Reverse;
            end if;

         when 's' =>
            if Lower = "select" then
               return Tok_Select;
            elsif Lower = "separate" then
               return Tok_Separate;
            elsif Lower = "subtype" then
               return Tok_Subtype;
            end if;

         when 't' =>
            if Lower = "tagged" then
               return Tok_Tagged;
            elsif Lower = "task" then
               return Tok_Task;
            elsif Lower = "terminate" then
               return Tok_Terminate;
            elsif Lower = "then" then
               return Tok_Then;
            elsif Lower = "type" then
               return Tok_Type;
            end if;

         when 'u' =>
            if Lower = "until" then
               return Tok_Until;
            elsif Lower = "use" then
               return Tok_Use;
            end if;

         when 'w' =>
            if Lower = "when" then
               return Tok_When;
            elsif Lower = "while" then
               return Tok_While;
            elsif Lower = "with" then
               return Tok_With;
            end if;

         when 'x' =>
            if Lower = "xor" then
               return Tok_Xor;
            end if;

         when others =>
            null;
      end case;

      return Tok_Ident;
   end Lookup_Keyword;

   -- =========================================================================
   -- Tick vs Character Literal Disambiguation (RM 2.2 / 2.5)
   -- =========================================================================

   function Is_Tick_Predecessor (K : Token_Kind) return Boolean is
   begin
      return K = Tok_Ident
        or else K = Tok_RParen
        or else K = Tok_All
        or else K = Tok_Char_Lit
        or else K = Tok_String_Lit;
   end Is_Tick_Predecessor;

   -- =========================================================================
   -- Source Line Splitting
   -- =========================================================================

   procedure Split_Lines
     (Content : String;
      Lines   : out Asis.Store.Str_Vecs.Vector)
   is
      I    : Positive;
      Last : constant Natural := Content'Last;
   begin
      Asis.Store.Str_Vecs.Clear (Lines);
      if Content'Length = 0 then
         return;
      end if;

      I := Content'First;
      while I <= Last loop
         declare
            Line_Start : constant Positive := I;
            Line_End   : Natural := I - 1;
         begin
            while I <= Last
              and then not Is_Line_Terminator (Content (I))
            loop
               Line_End := I;
               I := I + 1;
            end loop;

            Asis.Store.Str_Vecs.Append (Lines, To_Unbounded_String (Content (Line_Start .. Line_End)));

            if I <= Last then
               if Content (I) = ASCII.CR then
                  I := I + 1;
                  if I <= Last and then Content (I) = ASCII.LF then
                     I := I + 1;
                  end if;
               elsif Is_Line_Terminator (Content (I)) then
                  I := I + 1;
               end if;
            end if;
         end;
      end loop;
   end Split_Lines;

   -- =========================================================================
   -- Core Lexer
   -- =========================================================================

   procedure Lex_String
     (Source_File : String;
      Content     : String;
      Stream      : out Token_Stream;
      Diags       : in out A95_Diag.Diag_Bag)
   is
      First     : constant Positive := Content'First;
      Last      : constant Natural := Content'Last;
      Pos       : Positive := First;
      Line      : Positive := 1;
      Col       : Positive := 1;
      Prev_Kind : Token_Kind := Tok_EOF;

      function At_EOF return Boolean is
      begin
         return Pos > Last;
      end At_EOF;

      function Peek (Offset : Natural := 0) return Character is
      begin
         if Pos + Offset <= Last then
            return Content (Pos + Offset);
         else
            return ASCII.NUL;
         end if;
      end Peek;

      function Has_Chars (Count : Positive) return Boolean is
      begin
         return Pos + Count - 1 <= Last;
      end Has_Chars;

      procedure Advance (N : Positive := 1) is
      begin
         Pos := Pos + N;
         Col := Col + N;
      end Advance;

      procedure Emit
        (Kind      : Token_Kind;
         Start_Col : Positive;
         End_Col   : Positive;
         Text      : Name_Id := Nil_Name_Id)
      is
         Tok : constant Token :=
           (Kind => Kind,
            Span => (First_Line => Line,
                     First_Col  => Start_Col,
                     Last_Line  => Line,
                     Last_Col   => End_Col),
            Text => Text);
      begin
         Token_Vecs.Append (Stream.Tokens, Tok);
         Prev_Kind := Kind;
      end Emit;

      procedure Lex_Ident_Or_Keyword is
         Start_Pos  : constant Positive := Pos;
         Start_Col  : constant Positive := Col;
         Prev_Und   : Boolean := False;
         Had_Double : Boolean := False;
         Lead_Und   : constant Boolean := (Peek = '_');
      begin
         while not At_EOF
           and then (Is_Letter (Peek) or else Is_Digit (Peek) or else Peek = '_')
         loop
            if Peek = '_' then
               if Prev_Und then
                  Had_Double := True;
               end if;
               Prev_Und := True;
            else
               Prev_Und := False;
            end if;
            Advance;
         end loop;

         declare
            End_Col : constant Positive := Col - 1;
            Span    : constant Source_Span :=
              (First_Line => Line,
               First_Col  => Start_Col,
               Last_Line  => Line,
               Last_Col   => End_Col);
            Raw     : constant String := Content (Start_Pos .. Pos - 1);
            Lower   : constant String := To_Lower_Latin1 (Raw);
            Kind    : Token_Kind;
         begin
            if Lead_Und then
               A95_Diag.Error
                 (Diags, Source_File, Span,
                  "identifier cannot begin with an underscore");
            end if;
            if Had_Double then
               A95_Diag.Error
                 (Diags, Source_File, Span,
                  "identifier cannot contain consecutive underscores");
            end if;
            if Prev_Und and then not (Lead_Und and then Raw'Length = 1) then
               A95_Diag.Error
                 (Diags, Source_File, Span,
                  "identifier cannot end with an underscore");
            end if;

            if Lead_Und or else Had_Double or else Prev_Und then
               Kind := Tok_Ident;
            else
               Kind := Lookup_Keyword (Lower);
            end if;

            Emit (Kind, Start_Col, End_Col, Asis.Store.Intern (Raw));
         end;
      end Lex_Ident_Or_Keyword;

      -- Scan decimal digits & underscores; computes Value capped at 100 for base checks
      procedure Scan_Decimal_Digits
        (Digit_Count : out Natural;
         Small_Val   : out Natural;
         Overflow    : out Boolean;
         Lead_Und    : out Boolean;
         Trail_Und   : out Boolean;
         Double_Und  : out Boolean)
      is
         Prev_Und : Boolean := False;
      begin
         Digit_Count := 0;
         Small_Val   := 0;
         Overflow    := False;
         Lead_Und    := False;
         Trail_Und   := False;
         Double_Und  := False;

         if not At_EOF and then Peek = '_' then
            Lead_Und := True;
         end if;

         while not At_EOF and then (Is_Digit (Peek) or else Peek = '_') loop
            if Peek = '_' then
               if Prev_Und then
                  Double_Und := True;
               end if;
               Prev_Und := True;
            else
               declare
                  D : constant Natural :=
                    Character'Pos (Peek) - Character'Pos ('0');
               begin
                  Digit_Count := Digit_Count + 1;
                  if Small_Val <= 100 then
                     Small_Val := Small_Val * 10 + D;
                  else
                     Overflow := True;
                  end if;
                  Prev_Und := False;
               end;
            end if;
            Advance;
         end loop;

         Trail_Und := Prev_Und;
      end Scan_Decimal_Digits;

      procedure Scan_Based_Digits
        (Base_Val    : Natural;
         Check_Base  : Boolean;
         Digit_Count : out Natural;
         Bad_Digit   : out Boolean;
         Lead_Und    : out Boolean;
         Trail_Und   : out Boolean;
         Double_Und  : out Boolean)
      is
         Prev_Und : Boolean := False;
      begin
         Digit_Count := 0;
         Bad_Digit   := False;
         Lead_Und    := False;
         Trail_Und   := False;
         Double_Und  := False;

         if not At_EOF and then Peek = '_' then
            Lead_Und := True;
         end if;

         while not At_EOF
           and then (Hex_Digit_Val (Peek) >= 0 or else Peek = '_')
         loop
            if Peek = '_' then
               if Prev_Und then
                  Double_Und := True;
               end if;
               Prev_Und := True;
            else
               declare
                  D : constant Integer := Hex_Digit_Val (Peek);
               begin
                  Digit_Count := Digit_Count + 1;
                  if Check_Base and then D >= Integer (Base_Val) then
                     Bad_Digit := True;
                  end if;
                  Prev_Und := False;
               end;
            end if;
            Advance;
         end loop;

         Trail_Und := Prev_Und;
      end Scan_Based_Digits;

      procedure Report_Underscore_Errors
        (Start_Col  : Positive;
         Lead_Und   : Boolean;
         Trail_Und  : Boolean;
         Double_Und : Boolean)
      is
         End_C : Positive := Start_Col;
         Span  : Source_Span;
      begin
         if Col > Start_Col then
            End_C := Col - 1;
         end if;
         Span :=
           (First_Line => Line,
            First_Col  => Start_Col,
            Last_Line  => Line,
            Last_Col   => End_C);
         if Lead_Und then
            A95_Diag.Error
              (Diags, Source_File, Span,
               "invalid leading underscore in numeric literal");
         end if;
         if Double_Und then
            A95_Diag.Error
              (Diags, Source_File, Span,
               "consecutive underscores in numeric literal");
         end if;
         if Trail_Und then
            A95_Diag.Error
              (Diags, Source_File, Span,
               "invalid trailing underscore in numeric literal");
         end if;
      end Report_Underscore_Errors;

      procedure Lex_Number is
         Start_Pos : constant Positive := Pos;
         Start_Col : constant Positive := Col;
         Is_Real   : Boolean := False;
         DCnt      : Natural;
         Base_Val  : Natural;
         Base_Ovf  : Boolean;
         L_Und, T_Und, D_Und : Boolean;
      begin
         Scan_Decimal_Digits (DCnt, Base_Val, Base_Ovf, L_Und, T_Und, D_Und);
         Report_Underscore_Errors (Start_Col, L_Und, T_Und, D_Und);

         if not At_EOF
           and then (Peek = '#' or else (Peek = ':' and then Peek (1) /= '='))
         then
            -- Based literal: base#based_numeral[.based_numeral]#[E[+-]exp]
            -- or RM J.2 alternate delimiter: base:based_numeral[.based_numeral]:[E[+-]exp]
            declare
               Delim      : constant Character := Peek;
               Valid_Base : constant Boolean :=
                 (not Base_Ovf) and then (Base_Val >= 2) and then (Base_Val <= 16);
               Bad_Dig    : Boolean := False;
               BD_Cnt     : Natural;
            begin
               if not Valid_Base then
                  A95_Diag.Error
                    (Diags, Source_File,
                     (Line, Start_Col, Line, Col - 1),
                     "based literal base must be between 2 and 16");
               end if;

               Advance; -- consume '#' or ':'

               Scan_Based_Digits
                 (Base_Val, Valid_Base, BD_Cnt, Bad_Dig, L_Und, T_Und, D_Und);
               Report_Underscore_Errors (Start_Col, L_Und, T_Und, D_Und);
               if BD_Cnt = 0 then
                  A95_Diag.Error
                    (Diags, Source_File,
                     (Line, Start_Col, Line, Col - 1),
                     "expected digits in based literal");
               end if;
               if Bad_Dig then
                  A95_Diag.Error
                    (Diags, Source_File,
                     (Line, Start_Col, Line, Col - 1),
                     "digit out of range for base");
               end if;

               if not At_EOF and then Peek = '.' and then Peek (1) /= '.' then
                  Is_Real := True;
                  Advance; -- consume '.'
                  Scan_Based_Digits
                    (Base_Val, Valid_Base, BD_Cnt, Bad_Dig, L_Und, T_Und, D_Und);
                  Report_Underscore_Errors (Start_Col, L_Und, T_Und, D_Und);
                  if BD_Cnt = 0 then
                     A95_Diag.Error
                       (Diags, Source_File,
                        (Line, Start_Col, Line, Col - 1),
                        "expected fractional digits in based real literal");
                  end if;
                  if Bad_Dig then
                     A95_Diag.Error
                       (Diags, Source_File,
                        (Line, Start_Col, Line, Col - 1),
                        "digit out of range for base");
                  end if;
               end if;

               if not At_EOF and then Peek = Delim then
                  Advance; -- consume closing '#' or ':'
               else
                  A95_Diag.Error
                    (Diags, Source_File,
                     (Line, Start_Col, Line, Col - 1),
                     "missing closing '" & Delim & "' in based literal");
               end if;
            end;
         elsif not At_EOF and then Peek = '.' and then Peek (1) /= '.' then
            -- Decimal real literal (never steal '..')
            Is_Real := True;
            Advance; -- consume '.'
            declare
               F_Cnt, F_Val : Natural;
               F_Ovf        : Boolean;
            begin
               Scan_Decimal_Digits (F_Cnt, F_Val, F_Ovf, L_Und, T_Und, D_Und);
               Report_Underscore_Errors (Start_Col, L_Und, T_Und, D_Und);
               if F_Cnt = 0 then
                  A95_Diag.Error
                    (Diags, Source_File,
                     (Line, Start_Col, Line, Col - 1),
                     "expected digit after decimal point");
               end if;
            end;
         end if;

         -- Optional exponent: E[+|-]numeral
         if not At_EOF and then (Peek = 'E' or else Peek = 'e') then
            Advance; -- consume 'E'/'e'
            if not At_EOF and then Peek = '+' then
               Advance;
            elsif not At_EOF and then Peek = '-' then
               if not Is_Real then
                  A95_Diag.Error
                    (Diags, Source_File,
                     (Line, Start_Col, Line, Col),
                     "negative exponent not allowed in integer literal");
               end if;
               Advance;
            end if;

            declare
               E_Cnt, E_Val : Natural;
               E_Ovf        : Boolean;
            begin
               Scan_Decimal_Digits (E_Cnt, E_Val, E_Ovf, L_Und, T_Und, D_Und);
               Report_Underscore_Errors (Start_Col, L_Und, T_Und, D_Und);
               if E_Cnt = 0 then
                  A95_Diag.Error
                    (Diags, Source_File,
                     (Line, Start_Col, Line, Col - 1),
                     "expected exponent digits in numeric literal");
               end if;
            end;
         end if;

         -- RM 2.2(5): numeric literal cannot be immediately adjacent to a letter
         if not At_EOF and then Is_Letter (Peek) then
            A95_Diag.Error
              (Diags, Source_File,
               (Line, Start_Col, Line, Col),
               "missing separator between numeric literal and identifier");
         end if;

         declare
            End_Col : constant Positive := Col - 1;
            Raw     : constant String := Content (Start_Pos .. Pos - 1);
            Lit_K   : Token_Kind := Tok_Int_Lit;
         begin
            if Is_Real then
               Lit_K := Tok_Real_Lit;
            end if;
            Emit (Lit_K, Start_Col, End_Col, Asis.Store.Intern (Raw));
         end;
      end Lex_Number;

      procedure Lex_String_Lit (Delim : Character := '"') is
         Start_Pos  : constant Positive := Pos;
         Start_Col  : constant Positive := Col;
         Terminated : Boolean := False;
         Bad_Char   : Boolean := False;
         Has_Quote  : Boolean := False;
         Norm       : Unbounded_String;
      begin
         if Delim = '%' then
            Append (Norm, '"');
         end if;

         Advance; -- consume opening '"' or '%'
         while not At_EOF loop
            declare
               C : constant Character := Peek;
            begin
               if Is_Line_Terminator (C) then
                  exit;
               elsif C = Delim then
                  Advance; -- consume '"' or '%'
                  if not At_EOF and then Peek = Delim then
                     Advance; -- doubled delimiter escape "" or %%
                     if Delim = '%' then
                        Append (Norm, '%');
                     end if;
                  else
                     Terminated := True;
                     exit;
                  end if;
               else
                  if Delim = '%' and then C = '"' then
                     Has_Quote := True;
                  elsif not Is_Graphic (C) then
                     Bad_Char := True;
                  end if;
                  if Delim = '%' then
                     Append (Norm, C);
                  end if;
                  Advance;
               end if;
            end;
         end loop;

         if Delim = '%' then
            Append (Norm, '"');
         end if;

         declare
            End_Col : constant Positive := Col - 1;
            Span    : constant Source_Span :=
              (First_Line => Line,
               First_Col  => Start_Col,
               Last_Line  => Line,
               Last_Col   => End_Col);
            Raw_U   : Unbounded_String;
         begin
            if Delim = '%' then
               Raw_U := Norm;
            else
               Raw_U := To_Unbounded_String (Content (Start_Pos .. Pos - 1));
            end if;
            if not Terminated then
               A95_Diag.Error
                 (Diags, Source_File, Span, "unterminated string literal");
            end if;
            if Has_Quote then
               A95_Diag.Error
                 (Diags, Source_File, Span,
                  "quotation mark not allowed in '%'-delimited string literal");
            end if;
            if Bad_Char then
               A95_Diag.Error
                 (Diags, Source_File, Span,
                  "non-graphic character in string literal");
            end if;
            Emit (Tok_String_Lit, Start_Col, End_Col, Asis.Store.Intern (To_String (Raw_U)));
         end;
      end Lex_String_Lit;

   begin
      Stream.Source_File := To_Unbounded_String (Source_File);
      Token_Vecs.Clear (Stream.Tokens);
      Split_Lines (Content, Stream.Lines);

      while not At_EOF loop
         declare
            C : constant Character := Peek;
         begin
            -- Line terminators (RM 2.1(13), 2.2(3): CR, CRLF, LF, VT, FF)
            if C = ASCII.CR then
               Pos := Pos + 1;
               if not At_EOF and then Peek = ASCII.LF then
                  Pos := Pos + 1;
               end if;
               Line := Line + 1;
               Col  := 1;

            elsif C = ASCII.LF or else C = ASCII.VT or else C = ASCII.FF then
               Pos  := Pos + 1;
               Line := Line + 1;
               Col  := 1;

            -- Horizontal whitespace (SP, HT)
            elsif C = ' ' or else C = ASCII.HT then
               Advance;

            -- Legacy MS-DOS end-of-file marker (Ctrl-Z, 16#1A#) at end of source
            elsif C = ASCII.SUB then
               declare
                  Only_Trailing : Boolean := True;
               begin
                  for K in Pos + 1 .. Last loop
                     if Content (K) /= ASCII.SUB
                       and then not Is_Line_Terminator (Content (K))
                       and then Content (K) /= ' '
                       and then Content (K) /= ASCII.HT
                     then
                        Only_Trailing := False;
                        exit;
                     end if;
                  end loop;
                  if Only_Trailing then
                     exit;
                  else
                     declare
                        S_Col : constant Positive := Col;
                     begin
                        Advance;
                        A95_Diag.Error
                          (Diags, Source_File,
                           (Line, S_Col, Line, S_Col),
                           "illegal character '" & C & "'");
                        Emit
                          (Tok_Error, S_Col, S_Col,
                           Asis.Store.Intern ((1 => C)));
                     end;
                  end if;
               end;

            -- Comments: -- to end of line (RM 2.7(3))
            elsif C = '-' and then Has_Chars (2) and then Peek (1) = '-' then
               Advance (2);
               while not At_EOF
                 and then not Is_Line_Terminator (Peek)
               loop
                  Advance;
               end loop;

            -- Identifiers & 69 Reserved Words (including leading '_' error detection)
            elsif Is_Letter (C) or else C = '_' then
               Lex_Ident_Or_Keyword;

            -- Numeric literals
            elsif Is_Digit (C) then
               Lex_Number;

            -- String literals (including RM J.2 '%'-delimited string literals)
            elsif C = '"' or else C = '%' then
               Lex_String_Lit (C);

            -- Tick vs Character literal (exact RM 2.2 / 2.5 rule)
            elsif C = ''' then
               if Is_Tick_Predecessor (Prev_Kind) then
                  declare
                     S_Col : constant Positive := Col;
                  begin
                     Advance;
                     Emit (Tok_Tick, S_Col, S_Col, Asis.Store.Intern ("'"));
                  end;
               elsif Has_Chars (3)
                 and then Is_Graphic (Peek (1))
                 and then Peek (2) = '''
               then
                  declare
                     S_Pos : constant Positive := Pos;
                     S_Col : constant Positive := Col;
                  begin
                     Advance (3);
                     Emit
                       (Tok_Char_Lit, S_Col, S_Col + 2,
                        Asis.Store.Intern (Content (S_Pos .. S_Pos + 2)));
                  end;
               else
                  declare
                     S_Col : constant Positive := Col;
                  begin
                     Advance;
                     Emit (Tok_Tick, S_Col, S_Col, Asis.Store.Intern ("'"));
                  end;
               end if;

            -- Delimiters (compound checked before single-character)
            else
               declare
                  S_Col : constant Positive := Col;
                  C2    : Character := ASCII.NUL;
               begin
                  if Has_Chars (2) then
                     C2 := Peek (1);
                  end if;
                  case C is
                     when '=' =>
                        if C2 = '>' then
                           Advance (2);
                           Emit (Tok_Arrow, S_Col, S_Col + 1);
                        else
                           Advance;
                           Emit (Tok_EQ, S_Col, S_Col);
                        end if;

                     when '.' =>
                        if C2 = '.' then
                           Advance (2);
                           Emit (Tok_Dot_Dot, S_Col, S_Col + 1);
                        else
                           Advance;
                           Emit (Tok_Dot, S_Col, S_Col);
                        end if;

                     when '*' =>
                        if C2 = '*' then
                           Advance (2);
                           Emit (Tok_Star_Star, S_Col, S_Col + 1);
                        else
                           Advance;
                           Emit (Tok_Star, S_Col, S_Col);
                        end if;

                     when ':' =>
                        if C2 = '=' then
                           Advance (2);
                           Emit (Tok_Assign, S_Col, S_Col + 1);
                        else
                           Advance;
                           Emit (Tok_Colon, S_Col, S_Col);
                        end if;

                     when '/' =>
                        if C2 = '=' then
                           Advance (2);
                           Emit (Tok_NE, S_Col, S_Col + 1);
                        else
                           Advance;
                           Emit (Tok_Slash, S_Col, S_Col);
                        end if;

                     when '>' =>
                        if C2 = '=' then
                           Advance (2);
                           Emit (Tok_GE, S_Col, S_Col + 1);
                        elsif C2 = '>' then
                           Advance (2);
                           Emit (Tok_GG, S_Col, S_Col + 1);
                        else
                           Advance;
                           Emit (Tok_GT, S_Col, S_Col);
                        end if;

                     when '<' =>
                        if C2 = '=' then
                           Advance (2);
                           Emit (Tok_LE, S_Col, S_Col + 1);
                        elsif C2 = '<' then
                           Advance (2);
                           Emit (Tok_LL, S_Col, S_Col + 1);
                        elsif C2 = '>' then
                           Advance (2);
                           Emit (Tok_Box, S_Col, S_Col + 1);
                        else
                           Advance;
                           Emit (Tok_LT, S_Col, S_Col);
                        end if;

                     when '&' =>
                        Advance;
                        Emit (Tok_Ampersand, S_Col, S_Col);

                     when '(' =>
                        Advance;
                        Emit (Tok_LParen, S_Col, S_Col);

                     when ')' =>
                        Advance;
                        Emit (Tok_RParen, S_Col, S_Col);

                     when '+' =>
                        Advance;
                        Emit (Tok_Plus, S_Col, S_Col);

                     when ',' =>
                        Advance;
                        Emit (Tok_Comma, S_Col, S_Col);

                     when '-' =>
                        Advance;
                        Emit (Tok_Minus, S_Col, S_Col);

                     when ';' =>
                        Advance;
                        Emit (Tok_Semicolon, S_Col, S_Col);

                     when '|' | '!' =>
                        Advance;
                        Emit (Tok_Bar, S_Col, S_Col);

                     when others =>
                        Advance;
                        A95_Diag.Error
                          (Diags, Source_File,
                           (Line, S_Col, Line, S_Col),
                           "illegal character '" & C & "'");
                        Emit
                          (Tok_Error, S_Col, S_Col,
                           Asis.Store.Intern ((1 => C)));
                  end case;
               end;
            end if;
         end;
      end loop;

      -- Always append a final Tok_EOF token
      Token_Vecs.Append (Stream.Tokens, (Kind => Tok_EOF,
          Span => (First_Line => Line,
                   First_Col  => Col,
                   Last_Line  => Line,
                   Last_Col   => Col),
          Text => Nil_Name_Id));
   end Lex_String;

   -- =========================================================================
   -- File Lexer
   -- =========================================================================

   procedure Lex_File
     (Source_File : String;
      Stream      : out Token_Stream;
      Diags       : in out A95_Diag.Diag_Bag)
   is
      use Ada.Streams;
      use Ada.Streams.Stream_IO;

      F    : File_Type;
      Size : Ada.Streams.Stream_IO.Count;
   begin
      Stream.Source_File := To_Unbounded_String (Source_File);
      Token_Vecs.Clear (Stream.Tokens);
      Asis.Store.Str_Vecs.Clear (Stream.Lines);

      begin
         Open (F, In_File, Source_File);
      exception
         when Ada.IO_Exceptions.Name_Error
            | Ada.IO_Exceptions.Use_Error
            | Ada.IO_Exceptions.Status_Error =>
            A95_Diag.Error
              (Diags, Source_File, Nil_Source_Span,
               "cannot open source file '" & Source_File & "'");
            Token_Vecs.Append (Stream.Tokens, (Kind => Tok_EOF,
                Span => Nil_Source_Span,
                Text => Nil_Name_Id));
            return;
      end;

      Size := Stream_IO.Size (F);
      if Size = 0 then
         Close (F);
         Lex_String (Source_File, "", Stream, Diags);
         return;
      end if;

      declare
         Len    : constant Stream_Element_Offset := Stream_Element_Offset (Size);
         Buf    : Stream_Element_Array (1 .. Len);
         Last_E : Stream_Element_Offset;
         Text   : String (1 .. Natural (Size));
      begin
         Read (F, Buf, Last_E);
         Close (F);
         for I in 1 .. Natural (Last_E) loop
            Text (I) := Character'Val (Buf (Stream_Element_Offset (I)));
         end loop;
         Lex_String (Source_File, Text (1 .. Natural (Last_E)), Stream, Diags);
      exception
         when others =>
            if Is_Open (F) then
               Close (F);
            end if;
            raise;
      end;
   end Lex_File;

   -- =========================================================================
   -- Token Kind Human-Readable Image
   -- =========================================================================

   function Token_Kind_Image (K : Token_Kind) return String is
   begin
      case K is
         when Tok_EOF        => return "end of file";
         when Tok_Error      => return "invalid token";
         when Tok_Ident      => return "identifier";
         when Tok_Int_Lit    => return "integer literal";
         when Tok_Real_Lit   => return "real literal";
         when Tok_Char_Lit   => return "character literal";
         when Tok_String_Lit => return "string literal";

         when Tok_Abort      => return "abort";
         when Tok_Abs        => return "abs";
         when Tok_Abstract   => return "abstract";
         when Tok_Accept     => return "accept";
         when Tok_Access     => return "access";
         when Tok_Aliased    => return "aliased";
         when Tok_All        => return "all";
         when Tok_And        => return "and";
         when Tok_Array      => return "array";
         when Tok_At         => return "at";
         when Tok_Begin      => return "begin";
         when Tok_Body       => return "body";
         when Tok_Case       => return "case";
         when Tok_Constant   => return "constant";
         when Tok_Declare    => return "declare";
         when Tok_Delay      => return "delay";
         when Tok_Delta      => return "delta";
         when Tok_Digits     => return "digits";
         when Tok_Do         => return "do";
         when Tok_Else       => return "else";
         when Tok_Elsif      => return "elsif";
         when Tok_End        => return "end";
         when Tok_Entry      => return "entry";
         when Tok_Exception  => return "exception";
         when Tok_Exit       => return "exit";
         when Tok_For        => return "for";
         when Tok_Function   => return "function";
         when Tok_Generic    => return "generic";
         when Tok_Goto       => return "goto";
         when Tok_If         => return "if";
         when Tok_In         => return "in";
         when Tok_Is         => return "is";
         when Tok_Limited    => return "limited";
         when Tok_Loop       => return "loop";
         when Tok_Mod        => return "mod";
         when Tok_New        => return "new";
         when Tok_Not        => return "not";
         when Tok_Null       => return "null";
         when Tok_Of         => return "of";
         when Tok_Or         => return "or";
         when Tok_Others     => return "others";
         when Tok_Out        => return "out";
         when Tok_Package    => return "package";
         when Tok_Pragma     => return "pragma";
         when Tok_Private    => return "private";
         when Tok_Procedure  => return "procedure";
         when Tok_Protected  => return "protected";
         when Tok_Raise      => return "raise";
         when Tok_Range      => return "range";
         when Tok_Record     => return "record";
         when Tok_Rem        => return "rem";
         when Tok_Renames    => return "renames";
         when Tok_Requeue    => return "requeue";
         when Tok_Return     => return "return";
         when Tok_Reverse    => return "reverse";
         when Tok_Select     => return "select";
         when Tok_Separate   => return "separate";
         when Tok_Subtype    => return "subtype";
         when Tok_Tagged     => return "tagged";
         when Tok_Task       => return "task";
         when Tok_Terminate  => return "terminate";
         when Tok_Then       => return "then";
         when Tok_Type       => return "type";
         when Tok_Until      => return "until";
         when Tok_Use        => return "use";
         when Tok_When       => return "when";
         when Tok_While      => return "while";
         when Tok_With       => return "with";
         when Tok_Xor        => return "xor";

         when Tok_Ampersand  => return "&";
         when Tok_Tick       => return "'";
         when Tok_LParen     => return "(";
         when Tok_RParen     => return ")";
         when Tok_Star       => return "*";
         when Tok_Plus       => return "+";
         when Tok_Comma      => return ",";
         when Tok_Minus      => return "-";
         when Tok_Dot        => return ".";
         when Tok_Slash      => return "/";
         when Tok_Colon      => return ":";
         when Tok_Semicolon  => return ";";
         when Tok_LT         => return "<";
         when Tok_EQ         => return "=";
         when Tok_GT         => return ">";
         when Tok_Bar        => return "|";

         when Tok_Arrow      => return "=>";
         when Tok_Dot_Dot    => return "..";
         when Tok_Star_Star  => return "**";
         when Tok_Assign     => return ":=";
         when Tok_NE         => return "/=";
         when Tok_GE         => return ">=";
         when Tok_LE         => return "<=";
         when Tok_LL         => return "<<";
         when Tok_GG         => return ">>";
         when Tok_Box        => return "<>";
      end case;
   end Token_Kind_Image;

end A95_Lexer;
