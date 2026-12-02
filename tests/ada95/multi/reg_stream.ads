with Ada.Streams;

package Reg_Stream is
   type Mem_Stream is new Ada.Streams.Root_Stream_Type with record
      Buf   : Ada.Streams.Stream_Element_Array (1 .. 512);
      W_Pos : Ada.Streams.Stream_Element_Offset := 0;
      R_Pos : Ada.Streams.Stream_Element_Offset := 0;
   end record;

   procedure Read
     (Stream : in out Mem_Stream;
      Item   : out Ada.Streams.Stream_Element_Array;
      Last   : out Ada.Streams.Stream_Element_Offset);

   procedure Write
     (Stream : in out Mem_Stream;
      Item   : in Ada.Streams.Stream_Element_Array);

   procedure Reset (Stream : in out Mem_Stream);

   Write_Calls : Integer := 0;
   Read_Calls  : Integer := 0;

   type Custom_Int is record
      Val : Integer := 0;
   end record;

   procedure Custom_Write
     (Stream : access Ada.Streams.Root_Stream_Type'Class;
      Item   : in Custom_Int);

   procedure Custom_Read
     (Stream : access Ada.Streams.Root_Stream_Type'Class;
      Item   : out Custom_Int);

   for Custom_Int'Write use Custom_Write;
   for Custom_Int'Read  use Custom_Read;

   type Holder is record
      C   : Custom_Int;
      Tag : Integer := 0;
   end record;
end Reg_Stream;
