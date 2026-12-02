with Ada.Text_IO;           use Ada.Text_IO;
with Ada.Integer_Text_IO;
with Ada.Strings.Unbounded; use Ada.Strings.Unbounded;
with Ada.Sequential_IO;
with Ada.Direct_IO;

procedure Test_12_Unbounded_And_IO is
   type Byte_Rec is record
      A : Integer;
      B : Integer;
   end record;

   package Seq_IO is new Ada.Sequential_IO (Byte_Rec);
   package Dir_IO is new Ada.Direct_IO (Integer);

   U1   : Unbounded_String := To_Unbounded_String ("Ada");
   U2   : Unbounded_String;
   F    : File_Type;
   Line : String (1 .. 64);
   Last : Natural;
   SF   : Seq_IO.File_Type;
   R_In : Byte_Rec;
   DF   : Dir_IO.File_Type;
   D_V  : Integer := 0;
begin
   Append (U1, " 95");
   U2 := U1 & "!";
   Put_Line ("UB=" & To_String (U2));
   Put_Line ("UB_LEN=" & Integer'Image (Length (U2)));

   -- Text_IO file Create / Put_Line / Open / Get_Line / Delete
   Create (F, Out_File, "/tmp/ada95_test12_tio.txt");
   Put_Line (F, "Line One");
   Ada.Integer_Text_IO.Put (F, 42, Width => 0);
   New_Line (F);
   Close (F);

   Open (F, In_File, "/tmp/ada95_test12_tio.txt");
   Get_Line (F, Line, Last);
   Put_Line ("TIO_L1=" & Line (1 .. Last));
   Get_Line (F, Line, Last);
   Put_Line ("TIO_L2=" & Line (1 .. Last));
   Delete (F);

   -- Sequential_IO round-trip
   Seq_IO.Create (SF, Seq_IO.Out_File, "/tmp/ada95_test12_seq.bin");
   Seq_IO.Write (SF, (A => 11, B => 22));
   Seq_IO.Write (SF, (A => 33, B => 44));
   Seq_IO.Close (SF);

   Seq_IO.Open (SF, Seq_IO.In_File, "/tmp/ada95_test12_seq.bin");
   Seq_IO.Read (SF, R_In);
   Put_Line ("SEQ1=" & Integer'Image (R_In.A + R_In.B));
   Seq_IO.Read (SF, R_In);
   Put_Line ("SEQ2=" & Integer'Image (R_In.A + R_In.B));
   Seq_IO.Delete (SF);

   -- Direct_IO random-access round-trip
   Dir_IO.Create (DF, Dir_IO.Inout_File, "/tmp/ada95_test12_dir.bin");
   Dir_IO.Write (DF, 100, To => 1);
   Dir_IO.Write (DF, 200, To => 2);
   Dir_IO.Write (DF, 300, To => 3);
   Dir_IO.Read (DF, D_V, From => 2);
   Put_Line ("DIR2=" & Integer'Image (D_V));
   Dir_IO.Delete (DF);
end Test_12_Unbounded_And_IO;
