-- Neg 68: Duplicate 'Write stream attribute definition clause (RM 13.1(10))
with Ada.Streams;
procedure Neg_68_Dup_Stream_Attr_Clause is
   type T is record
      X : Integer := 0;
   end record;
   procedure W1 (S : access Ada.Streams.Root_Stream_Type'Class; Item : T);
   procedure W2 (S : access Ada.Streams.Root_Stream_Type'Class; Item : T);
   for T'Write use W1;
   for T'Write use W2;
   procedure W1 (S : access Ada.Streams.Root_Stream_Type'Class; Item : T) is
   begin
      null;
   end W1;
   procedure W2 (S : access Ada.Streams.Root_Stream_Type'Class; Item : T) is
   begin
      null;
   end W2;
begin
   null;
end Neg_68_Dup_Stream_Attr_Clause;
