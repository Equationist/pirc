-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: ISO/SIGAda Numerics Working Group Generic_Real_Types
--   (Rolf Ebert, Public Domain) -- real ISO/IEC 11729-style Ada 83 generic vector
--   and matrix linear algebra (matrix multiply, transpose, matvec, outer/dot ops).

with Text_IO;
with Calendar;
with Generic_Real_Types;

procedure Bench_NWG is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   package RT is new Generic_Real_Types(Long_Float);
   use RT;

   N : constant Integer := 48;
   A0 : Real_Matrix(1 .. N, 1 .. N);
   B0 : Real_Matrix(1 .. N, 1 .. N);
   V0 : Real_Vector(1 .. N);

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   procedure Init_Data is
   begin
      for I in 1 .. N loop
         V0(I) := Long_Float((I * 7) mod 19 - 9) * 0.05;
         for K in 1 .. N loop
            A0(I, K) := Long_Float(((I * 13 + K * 5) mod 29) - 14) * 0.02;
            B0(I, K) := Long_Float(((I * 3 - K * 11) mod 23) - 11) * 0.02;
         end loop;
         A0(I, I) := A0(I, I) + 1.5;
         B0(I, I) := B0(I, I) + 1.2;
      end loop;
   end Init_Data;

   function Run_One return Integer is
      C  : Real_Matrix(1 .. N, 1 .. N);
      BT : Real_Matrix(1 .. N, 1 .. N);
      X  : Real_Vector(1 .. N) := V0;
      Y  : Real_Vector(1 .. N);
      Acc : Long_Float := 0.0;
      Dot : Long_Float;
   begin
      BT := Transpose(B0);
      for Rep in 1 .. 40 loop
         C := A0 * BT + 0.01 * Long_Float(Rep) * Identity_Matrix(N);
         Y := C * X;
         Dot := Y * V0;
         Acc := Acc + Dot;
         X := (0.5 * X + 0.01 * Y) / (1.0 + abs(Dot) * 0.001);
      end loop;
      return Integer(Acc * 100.0);
   end Run_One;
begin
   Init_Data;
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
   Text_IO.Put("BENCH=ada_nwg MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_NWG;
