with Ada.Text_IO;                       use Ada.Text_IO;
with Ada.Numerics.Elementary_Functions; use Ada.Numerics.Elementary_Functions;
with Ada.Strings;                       use Ada.Strings;
with Ada.Strings.Fixed;                 use Ada.Strings.Fixed;
with Ada.Characters.Handling;           use Ada.Characters.Handling;
with Interfaces;                        use Interfaces;
with Ada.Unchecked_Conversion;

procedure Test_10_Stdlib_And_Rep is
   type Bits32 is mod 2**32;
   for Bits32'Size use 32;

   function To_Bits is new Ada.Unchecked_Conversion (Integer, Bits32);

   type Status_Code is (Ok, Warn, Err);
   for Status_Code use (Ok => 10, Warn => 20, Err => 40);

   S : constant String := Trim ("   Ada 95   ", Both);
   U : constant String := To_Upper (S);
   L : constant String := To_Lower ("HELLO");
   V : constant Unsigned_32 := Shift_Left (16#0001_0003#, 4);
   F : constant Float := Sqrt (16.0) + Cos (0.0);
   B : constant Bits32 := To_Bits (12345);
   St : Status_Code := Warn;
begin
   Put_Line ("TRIM=" & S);
   Put_Line ("UPPER=" & U);
   Put_Line ("LOWER=" & L);
   Put_Line ("IDX=" & Integer'Image (Index (S, "95")));
   Put_Line ("SHIFT=" & Unsigned_32'Image (V));
   Put_Line ("MATH=" & Integer'Image (Integer (F)));
   Put_Line ("UC=" & Bits32'Image (B));
   Put_Line ("ENUM=" & Status_Code'Image (St));
end Test_10_Stdlib_And_Rep;
