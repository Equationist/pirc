-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: USAF Whitaker & Eicholz Generic_Math_Functions
--   (1982-1986, Col. William A. Whitaker & Lt. Tim Eicholz, USAF, Public Domain)
--   Real 1,856-LOC Cody-Waite generic transcendental math library instantiated
--   on Long_Float (Sqrt, Exp, Log, Sin, Cos, Tan, Atan, Asin, Acos, Sinh, Cosh, Tanh).

with Text_IO;
with Calendar;
with Generic_Math_Functions;

procedure Bench_Codywait is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   package F_Math is new Generic_Math_Functions(Float);

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Run_One return Integer is
      Acc : Long_Float := 0.0;
      X, U : Float;
   begin
      for Round in 1 .. 14 loop
         for I in 1 .. 600 loop
            X := 0.05 + Float(I) * 0.005 + Float(Round) * 0.001;
            U := 0.01 + Float(I mod 80) * 0.01;
            Acc := Acc + Long_Float(F_Math.Sqrt(X))
                       + Long_Float(F_Math.Log(1.0 + X))
                       + Long_Float(F_Math.Sin(X))
                       + Long_Float(F_Math.Cos(X))
                       + Long_Float(F_Math.Tan(U))
                       + Long_Float(F_Math.Atan(X))
                       + Long_Float(F_Math.Asin(U))
                       + Long_Float(F_Math.Acos(U))
                       + Long_Float(F_Math.Sinh(U))
                       + Long_Float(F_Math.Tanh(U));
         end loop;
      end loop;
      return Integer(Acc * 10.0);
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
   Text_IO.Put("BENCH=ada_codywait MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Codywait;
