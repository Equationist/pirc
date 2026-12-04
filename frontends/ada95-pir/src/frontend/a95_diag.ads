-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Structured diagnostics for the Ada 95 frontend (lexer, parser, checker).

with A95_Containers.Vectors;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with A95_Ids; use A95_Ids;

package A95_Diag is

   type Severity_Kind is (Diag_Note, Diag_Warning, Diag_Error);

   type Diagnostic is record
      File     : Unbounded_String;
      Span     : Source_Span := Nil_Source_Span;
      Severity : Severity_Kind := Diag_Error;
      Msg      : Unbounded_String;
   end record;

   package Diag_Vecs is new A95_Containers.Vectors (Positive, Diagnostic);

   type Diag_Bag is record
      Items         : Diag_Vecs.Vector;
      Error_Count   : Natural := 0;
      Warning_Count : Natural := 0;
   end record;

   type Diag_Bag_Access is access all Diag_Bag;

   procedure Error
     (Bag  : in out Diag_Bag;
      File : String;
      Span : Source_Span;
      Msg  : String);

   procedure Warning
     (Bag  : in out Diag_Bag;
      File : String;
      Span : Source_Span;
      Msg  : String);

   procedure Note
     (Bag  : in out Diag_Bag;
      File : String;
      Span : Source_Span;
      Msg  : String);

   function Has_Errors (Bag : Diag_Bag) return Boolean;
   procedure Clear (Bag : in out Diag_Bag);
   procedure Print_All (Bag : Diag_Bag);

end A95_Diag;
