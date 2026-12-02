with Ada.Streams;
with Ada.Text_IO; use Ada.Text_IO;
with Reg_Stream;  use Reg_Stream;

procedure Multi_Streams_Main is
   type Local_Stream_Access is access all Ada.Streams.Root_Stream_Type'Class;

   S  : aliased Mem_Stream;
   SA : constant Local_Stream_Access := S'Access;
begin
   -- 1. Integer'Output / Integer'Input
   Reset (S);
   Integer'Output (SA, 67890);
   declare
      V : constant Integer := Integer'Input (SA);
   begin
      Put_Line ("INT_IO=" & Integer'Image (V));
   end;

   -- 2. String'Output / String'Input (including bounds)
   Reset (S);
   String'Output (SA, "hello");
   declare
      R : constant String := String'Input (SA);
   begin
      Put_Line ("STR_IO=" & R & "," & Integer'Image (R'First) & ","
                & Integer'Image (R'Last) & "," & Boolean'Image (R = "hello"));
   end;

   Reset (S);
   declare
      Src : constant String (3 .. 7) := "world";
   begin
      String'Output (SA, Src);
      declare
         Dst : constant String := String'Input (SA);
      begin
         Put_Line ("STR_BOUNDS=" & Dst & "," & Integer'Image (Dst'First) & ","
                   & Integer'Image (Dst'Last) & "," & Boolean'Image (Dst = "world"));
      end;
   end;

   -- 3. Holder'Write / Holder'Read invoking custom Custom_Int'Write/'Read (+1000 on wire)
   Reset (S);
   declare
      H         : constant Holder := (C => (Val => 234), Tag => 99);
      H2        : Holder := (C => (Val => 0), Tag => 0);
      Raw_Check : Integer := 0;
   begin
      Holder'Write (SA, H);
      Integer'Read (SA, Raw_Check);
      S.R_Pos := 0;
      Holder'Read (SA, H2);
      Put_Line ("HOLDER_IO=" & Integer'Image (Raw_Check) & ","
                & Integer'Image (H2.C.Val) & ","
                & Integer'Image (H2.Tag) & ","
                & Boolean'Image (H2 = H) & ","
                & Integer'Image (Write_Calls) & ","
                & Integer'Image (Read_Calls));
   end;

   -- 4. Direct S'Access expected stream type on Integer'Write / Integer'Read
   Reset (S);
   declare
      V : Integer := 0;
   begin
      Integer'Write (S'Access, 42);
      Integer'Read (S'Access, V);
      Put_Line ("DIRECT_ACCESS=" & Integer'Image (V));
   end;
end Multi_Streams_Main;
