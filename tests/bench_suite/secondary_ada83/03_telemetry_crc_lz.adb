-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark 03: Telemetry Framing + CRC + LZ77 Codec
--   Exercises byte-oriented Ada 83 arrays, sliding-window hash-chain matching
--   (Zip-Ada style), bit/modular arithmetic, and lossless roundtrip verification.

with Text_IO;
with Calendar;

procedure Bench_Telemetry_CRC_LZ is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   subtype Byte is Integer range 0 .. 255;
   Buf_Len : constant Integer := 32768;
   type Byte_Arr is array (Integer range 0 .. Buf_Len - 1) of Byte;
   type Out_Arr  is array (Integer range 0 .. Buf_Len * 2 - 1) of Byte;
   type Head_Arr is array (Integer range 0 .. 4095) of Integer;

   Src : Byte_Arr;
   Cmp : Out_Arr;
   Dst : Byte_Arr;
   Head : Head_Arr;
   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   procedure Init_Corpus is
      Seed : Integer := 7717;
      Pat  : constant array (0 .. 15) of Byte :=
         (65, 82, 73, 78, 67, 45, 52, 50, 57, 58, 79, 75, 44, 48, 49, 10);
   begin
      for I in 0 .. Buf_Len - 1 loop
         if (I mod 32) < 16 then
            Src(I) := Pat(I mod 16);
         else
            Seed := (Seed * 1103 + 31337) mod 65521;
            Src(I) := (Seed / 16) mod 256;
         end if;
      end loop;
   end Init_Corpus;

   function Compute_CRC16 (A : Byte_Arr; N : Integer) return Integer is
      Crc : Integer := 65535;
      B   : Integer;
   begin
      for I in 0 .. N - 1 loop
         B := A(I);
         for Bit in 0 .. 7 loop
            declare
               Top : Integer := Crc / 32768;
               Inb : Integer := (B / (2 ** (7 - Bit))) mod 2;
            begin
               Crc := (Crc mod 32768) * 2;
               if Top /= Inb then
                  -- XOR with 0x1021 using arithmetic on bit positions
                  -- Equivalent CRC-16-CCITT step via bit decomposition
                  declare
                     X : Integer := Crc;
                     P : Integer := 4129; -- 0x1021
                     R : Integer := 0;
                     W : Integer := 1;
                  begin
                     for K in 0 .. 15 loop
                        if ((X mod 2) /= (P mod 2)) then
                           R := R + W;
                        end if;
                        X := X / 2;
                        P := P / 2;
                        W := W * 2;
                     end loop;
                     Crc := R;
                  end;
               end if;
            end;
         end loop;
      end loop;
      return Crc;
   end Compute_CRC16;

   -- Fast Adler-style rolling checksum + LZ77 compress/decompress
   function Adler32_Like (A : Byte_Arr; N : Integer) return Integer is
      S1 : Integer := 1;
      S2 : Integer := 0;
   begin
      for I in 0 .. N - 1 loop
         S1 := (S1 + A(I)) mod 65521;
         S2 := (S2 + S1) mod 65521;
      end loop;
      return S2 * 1000 + (S1 mod 1000);
   end Adler32_Like;

   procedure LZ77_Compress (N : in Integer; Out_Len : out Integer) is
      Pos  : Integer := 0;
      Opos : Integer := 0;
      H, Cand, Dist, Len, Max_Len : Integer;
   begin
      for I in 0 .. 4095 loop
         Head(I) := -1;
      end loop;
      while Pos < N loop
         Len := 0;
         Dist := 0;
         if Pos + 3 < N then
            H := (Src(Pos) * 131 + Src(Pos + 1) * 17 + Src(Pos + 2)) mod 4096;
            Cand := Head(H);
            Head(H) := Pos;
            if Cand >= 0 and then (Pos - Cand) <= 2047 then
               Dist := Pos - Cand;
               Max_Len := N - Pos;
               if Max_Len > 63 then
                  Max_Len := 63;
               end if;
               while Len < Max_Len and then Src(Cand + Len) = Src(Pos + Len) loop
                  Len := Len + 1;
               end loop;
            end if;
         end if;
         if Len >= 4 then
            -- Match token: 128 | (Len) , Dist_Hi , Dist_Lo
            Cmp(Opos)     := 128 + Len;
            Cmp(Opos + 1) := Dist / 256;
            Cmp(Opos + 2) := Dist mod 256;
            Opos := Opos + 3;
            Pos  := Pos + Len;
         else
            -- Literal run (up to 64 bytes)
            declare
               Lit_Start : Integer := Pos;
               Lit_Len   : Integer := 1;
            begin
               Pos := Pos + 1;
               while Lit_Len < 64 and then Pos < N loop
                  if Pos + 3 < N then
                     H := (Src(Pos) * 131 + Src(Pos + 1) * 17 + Src(Pos + 2)) mod 4096;
                     Cand := Head(H);
                     if Cand >= 0 and then (Pos - Cand) <= 2047
                        and then Src(Cand) = Src(Pos)
                        and then Src(Cand + 1) = Src(Pos + 1)
                        and then Src(Cand + 2) = Src(Pos + 2)
                        and then Src(Cand + 3) = Src(Pos + 3) then
                        exit;
                     end if;
                     Head(H) := Pos;
                  end if;
                  Lit_Len := Lit_Len + 1;
                  Pos := Pos + 1;
               end loop;
               Cmp(Opos) := Lit_Len;
               Opos := Opos + 1;
               for K in 0 .. Lit_Len - 1 loop
                  Cmp(Opos) := Src(Lit_Start + K);
                  Opos := Opos + 1;
               end loop;
            end;
         end if;
      end loop;
      Out_Len := Opos;
   end LZ77_Compress;

   procedure LZ77_Decompress (In_Len : in Integer; Out_Len : out Integer) is
      Ipos : Integer := 0;
      Opos : Integer := 0;
      Tag, Len, Dist : Integer;
   begin
      while Ipos < In_Len loop
         Tag := Cmp(Ipos);
         Ipos := Ipos + 1;
         if Tag >= 128 then
            Len  := Tag - 128;
            Dist := Cmp(Ipos) * 256 + Cmp(Ipos + 1);
            Ipos := Ipos + 2;
            for K in 0 .. Len - 1 loop
               Dst(Opos) := Dst(Opos - Dist);
               Opos := Opos + 1;
            end loop;
         else
            for K in 0 .. Tag - 1 loop
               Dst(Opos) := Cmp(Ipos);
               Opos := Opos + 1;
               Ipos := Ipos + 1;
            end loop;
         end if;
      end loop;
      Out_Len := Opos;
   end LZ77_Decompress;

   function Run_One return Integer is
      Clen, Dlen, Chk : Integer := 0;
   begin
      for Rep in 1 .. 25 loop
         LZ77_Compress(Buf_Len, Clen);
         LZ77_Decompress(Clen, Dlen);
         Chk := (Chk + Clen + Dlen + Adler32_Like(Dst, Dlen)) mod 1000000007;
      end loop;
      Chk := (Chk + Compute_CRC16(Dst, 2048)) mod 1000000007;
      return Chk;
   end Run_One;
begin
   Init_Corpus;
   Chk := Run_One;
   for S in 1 .. Samples loop
      T0 := Calendar.Clock;
      Chk := Run_One;
      T1 := Calendar.Clock;
      Times(S) := Long_Float(Calendar."-"(T1, T0)) * 1000.0;
   end loop;
   for I in 2 .. Samples loop
      Tmp := Times(I);
      J := I - 1;
      while J >= 1 and then Times(J) > Tmp loop
         Times(J + 1) := Times(J);
         J := J - 1;
      end loop;
      Times(J + 1) := Tmp;
   end loop;
   Text_IO.Put("BENCH=ada_lz_crc MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Telemetry_CRC_LZ;
