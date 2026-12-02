package body Reg_Stream is
   procedure Read
     (Stream : in out Mem_Stream;
      Item   : out Ada.Streams.Stream_Element_Array;
      Last   : out Ada.Streams.Stream_Element_Offset)
   is
      use type Ada.Streams.Stream_Element_Offset;
   begin
      Last := Item'First - 1;
      for I in Item'Range loop
         if Stream.R_Pos >= Stream.W_Pos then
            exit;
         end if;
         Stream.R_Pos := Stream.R_Pos + 1;
         Item (I) := Stream.Buf (Stream.R_Pos);
         Last := I;
      end loop;
   end Read;

   procedure Write
     (Stream : in out Mem_Stream;
      Item   : in Ada.Streams.Stream_Element_Array)
   is
      use type Ada.Streams.Stream_Element_Offset;
   begin
      for I in Item'Range loop
         Stream.W_Pos := Stream.W_Pos + 1;
         Stream.Buf (Stream.W_Pos) := Item (I);
      end loop;
   end Write;

   procedure Reset (Stream : in out Mem_Stream) is
   begin
      Stream.W_Pos := 0;
      Stream.R_Pos := 0;
   end Reset;

   procedure Custom_Write
     (Stream : access Ada.Streams.Root_Stream_Type'Class;
      Item   : in Custom_Int)
   is
   begin
      Write_Calls := Write_Calls + 1;
      Integer'Write (Stream, Item.Val + 1000);
   end Custom_Write;

   procedure Custom_Read
     (Stream : access Ada.Streams.Root_Stream_Type'Class;
      Item   : out Custom_Int)
   is
      Raw : Integer := 0;
   begin
      Read_Calls := Read_Calls + 1;
      Integer'Read (Stream, Raw);
      Item.Val := Raw - 1000;
   end Custom_Read;
end Reg_Stream;
