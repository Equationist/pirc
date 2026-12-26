-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Raduenz, Suter & Christensen General-N FFT
--   (1993, USAF / Public Ada Library ASE2 Object 6728, "Analysis of an Ada
--   Based Version of Glassman's General N Point Fast Fourier Transform",
--   Computers & Mathematics with Applications, v26 n2, pp. 61-65, 1993).
--   Exercises general mixed-radix forward & inverse complex FFTs (N=512,
--   N=360 = 2^3*3^2*5, N=420 = 2^2*3*5*7).

with Text_IO;
with Calendar;
with Complex_Pkg;
with Type_Package;
with FFT_Pack;

procedure Bench_FFT is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   use Complex_Pkg;
   use Type_Package;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   procedure Init_Signal(Data : out Complex_Vector; Seed : in Integer) is
      Re, Im : Float;
   begin
      for I in Data'Range loop
         Re := Float(((I * 17 + Seed * 13) mod 97) - 48) * 0.025;
         Im := Float(((I * 31 + Seed * 7) mod 89) - 44) * 0.025;
         Data(I) := Complex_Of(Re, Im);
      end loop;
   end Init_Signal;

   function Run_Size(N : Integer; Reps : Integer) return Long_Float is
      Buf : Complex_Vector(1 .. N);
      Acc : Long_Float := 0.0;
   begin
      for R in 1 .. Reps loop
         Init_Signal(Buf, R + N);
         FFT_Pack.FFT(Buf, False);
         for I in 1 .. N loop
            if (I mod 7) = 0 then
               Acc := Acc + Long_Float(Real_Part(Buf(I))) * 0.01
                          - Long_Float(Imag_Part(Buf(I))) * 0.005;
            end if;
         end loop;
         FFT_Pack.FFT(Buf, True);
         for I in 1 .. N loop
            if (I mod 11) = 0 then
               Acc := Acc + Long_Float(Real_Part(Buf(I))) * 0.1
                          + Long_Float(Imag_Part(Buf(I))) * 0.1;
            end if;
         end loop;
      end loop;
      return Acc;
   end Run_Size;

   function Run_One return Integer is
      Total : Long_Float := 0.0;
   begin
      Total := Total + Run_Size(512, 96);
      Total := Total + Run_Size(360, 96);
      Total := Total + Run_Size(420, 84);
      return Integer(Total * 100.0);
   end Run_One;
begin
   Chk := Run_One; -- warmup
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
   Text_IO.Put("BENCH=ada_fft MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_FFT;
