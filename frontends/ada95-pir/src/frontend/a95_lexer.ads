-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Complete Ada 95 (ISO/IEC 8652:1995 Chapter 2) lexical analyzer.
-- Supports ISO 8859-1 Latin-1 identifiers, all 69 Ada 95 reserved words,
-- decimal and based numeric literals, string and character literals with
-- exact tick-vs-character-literal disambiguation, and source line tracking.

with Ada.Containers.Vectors;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with A95_Ids; use A95_Ids;
with A95_Diag;
with Asis.Store;

package A95_Lexer is

   type Token_Kind is
     (Tok_EOF,
      Tok_Error,

      -- Literals and identifiers
      Tok_Ident,
      Tok_Int_Lit,
      Tok_Real_Lit,
      Tok_Char_Lit,
      Tok_String_Lit,

      -- 69 Ada 95 Reserved Words (RM 2.9, alphabetical)
      Tok_Abort,
      Tok_Abs,
      Tok_Abstract,
      Tok_Accept,
      Tok_Access,
      Tok_Aliased,
      Tok_All,
      Tok_And,
      Tok_Array,
      Tok_At,
      Tok_Begin,
      Tok_Body,
      Tok_Case,
      Tok_Constant,
      Tok_Declare,
      Tok_Delay,
      Tok_Delta,
      Tok_Digits,
      Tok_Do,
      Tok_Else,
      Tok_Elsif,
      Tok_End,
      Tok_Entry,
      Tok_Exception,
      Tok_Exit,
      Tok_For,
      Tok_Function,
      Tok_Generic,
      Tok_Goto,
      Tok_If,
      Tok_In,
      Tok_Is,
      Tok_Limited,
      Tok_Loop,
      Tok_Mod,
      Tok_New,
      Tok_Not,
      Tok_Null,
      Tok_Of,
      Tok_Or,
      Tok_Others,
      Tok_Out,
      Tok_Package,
      Tok_Pragma,
      Tok_Private,
      Tok_Procedure,
      Tok_Protected,
      Tok_Raise,
      Tok_Range,
      Tok_Record,
      Tok_Rem,
      Tok_Renames,
      Tok_Requeue,
      Tok_Return,
      Tok_Reverse,
      Tok_Select,
      Tok_Separate,
      Tok_Subtype,
      Tok_Tagged,
      Tok_Task,
      Tok_Terminate,
      Tok_Then,
      Tok_Type,
      Tok_Until,
      Tok_Use,
      Tok_When,
      Tok_While,
      Tok_With,
      Tok_Xor,

      -- Single-character delimiters (RM 2.2)
      Tok_Ampersand,   -- &
      Tok_Tick,        -- '
      Tok_LParen,      -- (
      Tok_RParen,      -- )
      Tok_Star,        -- *
      Tok_Plus,        -- +
      Tok_Comma,       -- ,
      Tok_Minus,       -- -
      Tok_Dot,         -- .
      Tok_Slash,       -- /
      Tok_Colon,       -- :
      Tok_Semicolon,   -- ;
      Tok_LT,          -- <
      Tok_EQ,          -- =
      Tok_GT,          -- >
      Tok_Bar,         -- |

      -- Compound delimiters (RM 2.2)
      Tok_Arrow,       -- =>
      Tok_Dot_Dot,     -- ..
      Tok_Star_Star,   -- **
      Tok_Assign,      -- :=
      Tok_NE,          -- /=
      Tok_GE,          -- >=
      Tok_LE,          -- <=
      Tok_LL,          -- <<
      Tok_GG,          -- >>
      Tok_Box);        -- <>

   type Token is record
      Kind : Token_Kind  := Tok_EOF;
      Span : Source_Span := Nil_Source_Span;
      Text : Name_Id     := Nil_Name_Id; -- exact source image (for literals/idents)
   end record;

   package Token_Vecs is new Ada.Containers.Vectors (Positive, Token);

   type Token_Stream is record
      Source_File : Unbounded_String;
      Tokens      : Token_Vecs.Vector;
      Lines       : Asis.Store.Str_Vecs.Vector;
   end record;

   procedure Lex_String
     (Source_File : String;
      Content     : String;
      Stream      : out Token_Stream;
      Diags       : in out A95_Diag.Diag_Bag);

   procedure Lex_File
     (Source_File : String;
      Stream      : out Token_Stream;
      Diags       : in out A95_Diag.Diag_Bag);

   function Token_Kind_Image (K : Token_Kind) return String;

end A95_Lexer;
