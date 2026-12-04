-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Structured diagnostics for the Ada 95 frontend (lexer, parser, checker).

with Ada.Strings;
with Ada.Strings.Fixed;
with Ada.Text_IO;

package body A95_Diag is

   function Nat_Image (N : Natural) return String is
   begin
      return Ada.Strings.Fixed.Trim (Natural'Image (N), Ada.Strings.Left);
   end Nat_Image;

   procedure Add_Diag
     (Bag  : in out Diag_Bag;
      File : String;
      Span : Source_Span;
      Sev  : Severity_Kind;
      Msg  : String)
   is
      D : constant Diagnostic :=
        (File     => To_Unbounded_String (File),
         Span     => Span,
         Severity => Sev,
         Msg      => To_Unbounded_String (Msg));
   begin
      Diag_Vecs.Append (Bag.Items, D);
      case Sev is
         when Diag_Error =>
            Bag.Error_Count := Bag.Error_Count + 1;
         when Diag_Warning =>
            Bag.Warning_Count := Bag.Warning_Count + 1;
         when Diag_Note =>
            null;
      end case;
   end Add_Diag;

   procedure Error
     (Bag  : in out Diag_Bag;
      File : String;
      Span : Source_Span;
      Msg  : String)
   is
   begin
      Add_Diag (Bag, File, Span, Diag_Error, Msg);
   end Error;

   procedure Warning
     (Bag  : in out Diag_Bag;
      File : String;
      Span : Source_Span;
      Msg  : String)
   is
   begin
      Add_Diag (Bag, File, Span, Diag_Warning, Msg);
   end Warning;

   procedure Note
     (Bag  : in out Diag_Bag;
      File : String;
      Span : Source_Span;
      Msg  : String)
   is
   begin
      Add_Diag (Bag, File, Span, Diag_Note, Msg);
   end Note;

   function Has_Errors (Bag : Diag_Bag) return Boolean is
   begin
      return Bag.Error_Count > 0;
   end Has_Errors;

   procedure Clear (Bag : in out Diag_Bag) is
   begin
      Diag_Vecs.Clear (Bag.Items);
      Bag.Error_Count := 0;
      Bag.Warning_Count := 0;
   end Clear;

   procedure Print_All (Bag : Diag_Bag) is
   begin
      for I in 1 .. Natural (Diag_Vecs.Length (Bag.Items)) loop
         declare
            D        : constant Diagnostic := Diag_Vecs.Element (Bag.Items, I);
            File_Str : constant String := To_String (D.File);
            File_Out : Unbounded_String;
            Sev_Out  : Unbounded_String;
            Line_Str : constant String := Nat_Image (D.Span.First_Line);
            Col_Str  : constant String := Nat_Image (D.Span.First_Col);
         begin
            if File_Str'Length > 0 then
               File_Out := To_Unbounded_String (File_Str);
            else
               File_Out := To_Unbounded_String ("<input>");
            end if;
            case D.Severity is
               when Diag_Error =>
                  Sev_Out := To_Unbounded_String ("error");
               when Diag_Warning =>
                  Sev_Out := To_Unbounded_String ("warning");
               when Diag_Note =>
                  Sev_Out := To_Unbounded_String ("note");
            end case;
            Ada.Text_IO.Put_Line
              (Ada.Text_IO.Standard_Error,
               To_String (File_Out) & ":" & Line_Str & ":" & Col_Str & ": " &
               To_String (Sev_Out) & ": " & To_String (D.Msg));
         end;
      end loop;
   end Print_All;

end A95_Diag;
