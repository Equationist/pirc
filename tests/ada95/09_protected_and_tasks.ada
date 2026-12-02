with Ada.Text_IO; use Ada.Text_IO;

procedure Test_09_Protected_And_Tasks is
   protected Buffer is
      procedure Write (V : Integer);
      function Peek return Integer;
      entry Read (V : out Integer);
   private
      Data  : Integer := 0;
      Ready : Boolean := False;
   end Buffer;

   protected body Buffer is
      procedure Write (V : Integer) is
      begin
         Data := V;
         Ready := True;
      end Write;

      function Peek return Integer is
      begin
         return Data;
      end Peek;

      entry Read (V : out Integer) when Ready is
      begin
         V := Data;
         Ready := False;
      end Read;
   end Buffer;

   task Producer;
   task body Producer is
   begin
      Buffer.Write (777);
   end Producer;

   Got : Integer := 0;
begin
   Buffer.Read (Got);
   Put_Line ("PROT_GOT=" & Integer'Image (Got));
   Put_Line ("PROT_PEEK=" & Integer'Image (Buffer.Peek));
end Test_09_Protected_And_Tasks;
