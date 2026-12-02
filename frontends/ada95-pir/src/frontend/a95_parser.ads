-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Recursive-descent Ada 95 (RM Annex P) parser producing ASIS 2.0
-- Compilation_Unit and Element trees directly in Asis.Store.

with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with A95_Ids; use A95_Ids;
with A95_Diag;
with A95_Lexer; use A95_Lexer;
with Asis;
with Asis.Store;

package A95_Parser is

   -- Parse one or more Ada 95 compilation units from source text into Ctx.
   procedure Parse_Source
     (Ctx         : Context_Id;
      Source_File : String;
      Content     : String;
      Origin      : Asis.Unit_Origins := Asis.An_Application_Unit;
      Units       : out Asis.Store.Unit_Vecs.Vector;
      Diags       : in out A95_Diag.Diag_Bag);

   -- Parse one or more Ada 95 compilation units from a file on disk into Ctx.
   procedure Parse_File
     (Ctx         : Context_Id;
      Source_File : String;
      Origin      : Asis.Unit_Origins := Asis.An_Application_Unit;
      Units       : out Asis.Store.Unit_Vecs.Vector;
      Diags       : in out A95_Diag.Diag_Bag);

   -- Parser state shared across A95_Parser child packages
   type Parse_State is record
      Ctx         : Context_Id := Nil_Context_Id;
      Unit        : Unit_Id    := Nil_Unit_Id;
      Origin      : Asis.Unit_Origins := Asis.An_Application_Unit;
      TS          : Token_Stream;
      Pos         : Positive   := 1;
      Diags       : access A95_Diag.Diag_Bag := null;
      Panic_Mode  : Boolean    := False;
   end record;

   -- Token cursor helpers
   function Cur (P : Parse_State) return Token;
   function Cur_Kind (P : Parse_State) return Token_Kind;
   function Peek (P : Parse_State; Offset : Natural := 1) return Token;
   function Peek_Kind (P : Parse_State; Offset : Natural := 1) return Token_Kind;
   function Prev_Span (P : Parse_State) return Source_Span;
   function Span_From (Start_S, End_S : Source_Span) return Source_Span;

   procedure Advance (P : in out Parse_State);
   function Match (P : in out Parse_State; K : Token_Kind) return Boolean;
   procedure Expect (P : in out Parse_State; K : Token_Kind; Context_Msg : String := "");
   procedure Error_Cur (P : in out Parse_State; Msg : String);
   procedure Error_Span (P : in out Parse_State; Sp : Source_Span; Msg : String);
   procedure Sync_To_Semicolon (P : in out Parse_State);

   -- Shared identifier / defining name / pragma / operator utilities
   function Classify_Operator (S : String) return Asis.Operator_Kinds;
   function Classify_Pragma (S : String) return Asis.Pragma_Kinds;
   function Classify_Attribute (S : String) return Asis.Attribute_Kinds;
   function Is_Operator_Literal (S : String) return Boolean;

   function Parse_Defining_Identifier (P : in out Parse_State) return Node_Id;
   function Parse_Defining_Designator (P : in out Parse_State) return Node_Id;
   function Parse_Defining_Program_Unit_Name (P : in out Parse_State) return Node_Id;
   function Parse_Pragma (P : in out Parse_State) return Node_Id;
   function Parse_Use_Clause (P : in out Parse_State) return Node_Id;
   function Parse_With_Clause (P : in out Parse_State) return Node_Id;

   -- Shared expression / dotted name constructors
   function Make_Ident_Expr
     (P    : Parse_State;
      Text : Name_Id;
      Sp   : Source_Span) return Node_Id;
   function Make_Ident_Expr (P : Parse_State; Tok : Token) return Node_Id;
   function Make_Op_Expr
     (P       : Parse_State;
      Op_Kind : Asis.Operator_Kinds;
      Op_Name : Name_Id;
      Sp      : Source_Span) return Node_Id;
   function Make_Op_Expr (P : Parse_State; Tok : Token) return Node_Id;
   function Make_Selected_Component
     (P        : Parse_State;
      Prefix   : Node_Id;
      Selector : Node_Id) return Node_Id;
   function Parse_Dotted_Name
     (P        : in out Parse_State;
      Allow_Op : Boolean := False) return Node_Id;

   -- Flatten a defining program unit name or selected name to dotted string ("A.B.C")
   function Dotted_Name_Of (N : Node_Id) return String;

end A95_Parser;
