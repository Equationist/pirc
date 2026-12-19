-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Embedded Ada 83 MCU Kernel 2:
--   Avionics CAN / ARINC-429 Frame Codec + CRC-16-CCITT + TMR Sensor Voter
--   Exercises constrained subtypes, bit-level integer arithmetic, byte buffer
--   framing, triple-modular-redundancy voting, and deterministic fault detection.

function Ada_Can_Crc return Integer is
   subtype Byte_Val  is Integer range 0 .. 255;
   subtype Buf_Idx   is Integer range 0 .. 15;
   subtype Label_Val is Integer range 0 .. 255;

   type Byte_Buf is array (Buf_Idx) of Byte_Val;
   type Triplet  is array (1 .. 3) of Integer;

   Buf      : Byte_Buf;
   S1       : Integer := 1;
   S2       : Integer := 0;
   Seed     : Integer := 19371;
   Valid_Ct : Integer := 0;

   procedure Mix (Val : Integer) is
      V : Integer := Val mod 65521;
   begin
      S1 := (S1 + V) mod 65521;
      S2 := (S2 + S1) mod 32749;
   end Mix;

   -- Bitwise CRC-16-CCITT (poly 0x1021, init 0xFFFF) using pure Ada 83 arithmetic
   function CRC16_CCITT (Data : Byte_Buf; Len : Integer) return Integer is
      Crc : Integer := 65535;
      B   : Integer;
      Hi  : Integer;
      Bit : Integer;
      Xor_Hi : Integer;
   begin
      for I in 0 .. Len - 1 loop
         B := Data (I);
         -- XOR high byte of Crc with B
         Hi := Crc / 256;
         Xor_Hi := 0;
         declare
            P  : Integer := 1;
            A1 : Integer := Hi;
            B1 : Integer := B;
         begin
            for K in 1 .. 8 loop
               if ((A1 mod 2) /= (B1 mod 2)) then
                  Xor_Hi := Xor_Hi + P;
               end if;
               A1 := A1 / 2;
               B1 := B1 / 2;
               P  := P * 2;
            end loop;
         end;
         Crc := Xor_Hi * 256 + (Crc mod 256);

         for K in 1 .. 8 loop
            Bit := Crc / 32768;
            Crc := (Crc mod 32768) * 2;
            if Bit = 1 then
               -- XOR with 0x1021 (bits 12, 5, 0 = 4096 + 32 + 1)
               if ((Crc / 4096) mod 2) = 1 then Crc := Crc - 4096; else Crc := Crc + 4096; end if;
               if ((Crc / 32)   mod 2) = 1 then Crc := Crc - 32;   else Crc := Crc + 32;   end if;
               if (Crc mod 2)          = 1 then Crc := Crc - 1;    else Crc := Crc + 1;    end if;
            end if;
         end loop;
      end loop;
      return Crc;
   end CRC16_CCITT;

   function TMR_Vote (T : Triplet) return Integer is
      A : constant Integer := T (1);
      B : constant Integer := T (2);
      C : constant Integer := T (3);
   begin
      if (A <= B and then B <= C) or else (C <= B and then B <= A) then
         return B;
      elsif (B <= A and then A <= C) or else (C <= A and then A <= B) then
         return A;
      else
         return C;
      end if;
   end TMR_Vote;

begin
   for I in Buf_Idx loop
      Buf (I) := 0;
   end loop;

   for Frame in 1 .. 48 loop
      Seed := (Seed * 1103 + 7919) mod 65521;
      declare
         Lbl  : constant Label_Val := (Frame * 13 + Seed) mod 256;
         Rpm  : constant Integer := (Seed * 3 + Frame * 17) mod 16384;
         Temp : constant Integer := ((Seed / 7) + Frame * 5) mod 256;
         Pres : constant Integer := ((Seed / 11) + Frame * 29) mod 4096;
         Crc  : Integer;
         Rx_Crc : Integer;
         Sensors : Triplet;
         Voted : Integer;
      begin
         Buf (0) := 170; -- 0xAA sync
         Buf (1) := Lbl;
         Buf (2) := Rpm / 256;
         Buf (3) := Rpm mod 256;
         Buf (4) := Temp;
         Buf (5) := Pres / 256;
         Buf (6) := Pres mod 256;
         Buf (7) := (Frame * 7) mod 256;

         Crc := CRC16_CCITT (Buf, 8);
         Buf (8) := Crc / 256;
         Buf (9) := Crc mod 256;

         Rx_Crc := Buf (8) * 256 + Buf (9);
         if CRC16_CCITT (Buf, 8) = Rx_Crc then
            Valid_Ct := Valid_Ct + 1;
         end if;

         Sensors (1) := Rpm;
         Sensors (2) := Rpm + ((Frame mod 5) - 2);
         Sensors (3) := Rpm + ((Frame mod 7) - 3);
         Voted := TMR_Vote (Sensors);

         Mix (Voted);
         Mix (Crc);
         Mix (Pres + Temp * 16);
      end;
   end loop;

   Mix (Valid_Ct);
   return S2 * 65536 + S1;
end Ada_Can_Crc;
