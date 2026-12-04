-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Regression test: strict 7-bit Ada 83 Character enum-rep >= 128 string literals
-- and >127-char source lines / string literals (DIANA USERPK.PNAME BYTE length).

with Text_IO;

procedure Selfhost_7Bit_And_Lines is
   -- 1-byte enum representation with codes >= 128 (must not call Character'Val on >= 128)
   type Hi_Byte_Char is ('A', 'B', 'C', 'D');
   for Hi_Byte_Char use ('A' => 128, 'B' => 192, 'C' => 254, 'D' => 255);
   for Hi_Byte_Char'Size use 8;
   type Hi_Byte_Str is array (Positive range <>) of Hi_Byte_Char;

   -- 2-byte enum representation with codes > 255
   type Wide_Char is ('X', 'Y', 'Z');
   for Wide_Char use ('X' => 300, 'Y' => 1025, 'Z' => 65000);
   for Wide_Char'Size use 16;
   type Wide_Str is array (Positive range <>) of Wide_Char;

   HB : constant Hi_Byte_Str := "ABCD";
   WS : constant Wide_Str := "XYZ";

   -- Source line > 127 characters (166 chars) and string literal > 127 characters (140 chars) exercising DIANA USERPK.PNAME LEN: BYTE (0..255) without 7-bit overflow!
   Long_Str : constant String := "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdef";

   Ok : Boolean := True;

   -- Non-1-based slice helper
   function Slice_Sum (S : String) return Natural is
      Tot : Natural := 0;
   begin
      for I in S'Range loop
         Tot := Tot + Character'Pos (S (I));
      end loop;
      return Tot;
   end Slice_Sum;
begin
   if HB'Length /= 4
     or else HB (1) /= 'A' or else HB (2) /= 'B'
     or else HB (3) /= 'C' or else HB (4) /= 'D'
     or else Hi_Byte_Char'Pos (HB (1)) /= 0
     or else Hi_Byte_Char'Pos (HB (4)) /= 3
   then
      Text_IO.Put_Line ("FAIL hi_byte_str");
      Ok := False;
   end if;

   if WS'Length /= 3
     or else WS (1) /= 'X' or else WS (2) /= 'Y' or else WS (3) /= 'Z'
     or else Wide_Char'Pos (WS (1)) /= 0
     or else Wide_Char'Pos (WS (3)) /= 2
   then
      Text_IO.Put_Line ("FAIL wide_str");
      Ok := False;
   end if;

   if Long_Str'Length /= 140
     or else Long_Str (1) /= '0'
     or else Long_Str (128) /= '3'
     or else Long_Str (140) /= 'f'
   then
      Text_IO.Put_Line ("FAIL long_str");
      Ok := False;
   end if;

   if Slice_Sum (Long_Str (128 .. 140)) /=
      Character'Pos ('3') + Character'Pos ('4') + Character'Pos ('5') +
      Character'Pos ('6') + Character'Pos ('7') + Character'Pos ('8') +
      Character'Pos ('9') + Character'Pos ('a') + Character'Pos ('b') +
      Character'Pos ('c') + Character'Pos ('d') + Character'Pos ('e') +
      Character'Pos ('f')
   then
      Text_IO.Put_Line ("FAIL slice_sum");
      Ok := False;
   end if;

   if Ok then
      Text_IO.Put_Line ("SELFHOST_7BIT_AND_LINES_OK");
   end if;
end Selfhost_7Bit_And_Lines;
