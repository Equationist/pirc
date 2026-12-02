-- ISO/IEC 8652:1995 A.12.2
with Ada.Streams;

package Ada.Text_IO.Text_Streams is
   type Stream_Access is access all Ada.Streams.Root_Stream_Type'Class;

   function Stream (File : in File_Type) return Stream_Access;
end Ada.Text_IO.Text_Streams;
