-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark 04: Generic Dense LU + Cholesky Solver
--   Exercises Ada 83 unconstrained 2D floating-point arrays, row pivoting,
--   triangular solves, and loop bounds-check optimization.

with Text_IO;
with Calendar;

procedure Bench_Dense_LU_Chol is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   N : constant Integer := 160;
   subtype Idx is Integer range 1 .. N;
   type Matrix is array (Integer range <>, Integer range <>) of Long_Float;
   type Vector is array (Integer range <>) of Long_Float;
   type Piv_Arr is array (Idx) of Integer;

   A : Matrix(1 .. N, 1 .. N);
   C : Matrix(1 .. N, 1 .. N);
   B : Vector(1 .. N);
   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Sqrt_Approx (X : Long_Float) return Long_Float is
      G : Long_Float;
   begin
      if X <= 0.0 then
         return 0.0;
      end if;
      G := X * 0.5 + 0.5;
      for It in 1 .. 12 loop
         G := 0.5 * (G + X / G);
      end loop;
      return G;
   end Sqrt_Approx;

   procedure LU_Factor_Solve (A : in out Matrix; B : in out Vector) is
      Piv  : Piv_Arr;
      MaxV, T, Fac : Long_Float;
      Prow, TmpI : Integer;
   begin
      for I in A'Range(1) loop
         Piv(I) := I;
      end loop;
      for K in A'First(1) .. A'Last(1) - 1 loop
         Prow := K;
         MaxV := abs A(K, K);
         for I in K + 1 .. A'Last(1) loop
            if abs A(I, K) > MaxV then
               MaxV := abs A(I, K);
               Prow := I;
            end if;
         end loop;
         if Prow /= K then
            TmpI := Piv(K); Piv(K) := Piv(Prow); Piv(Prow) := TmpI;
            for J in A'Range(2) loop
               T := A(K, J); A(K, J) := A(Prow, J); A(Prow, J) := T;
            end loop;
            T := B(K); B(K) := B(Prow); B(Prow) := T;
         end if;
         for I in K + 1 .. A'Last(1) loop
            Fac := A(I, K) / A(K, K);
            A(I, K) := Fac;
            for J in K + 1 .. A'Last(2) loop
               A(I, J) := A(I, J) - Fac * A(K, J);
            end loop;
         end loop;
      end loop;

      for I in A'First(1) + 1 .. A'Last(1) loop
         T := B(I);
         for J in A'First(1) .. I - 1 loop
            T := T - A(I, J) * B(J);
         end loop;
         B(I) := T;
      end loop;
      for I in reverse A'Range(1) loop
         T := B(I);
         for J in I + 1 .. A'Last(1) loop
            T := T - A(I, J) * B(J);
         end loop;
         B(I) := T / A(I, I);
      end loop;
   end LU_Factor_Solve;

   procedure Cholesky (A : in out Matrix) is
      S : Long_Float;
   begin
      for J in A'Range(1) loop
         S := A(J, J);
         for K in A'First(1) .. J - 1 loop
            S := S - A(J, K) * A(J, K);
         end loop;
         A(J, J) := Sqrt_Approx(S);
         for I in J + 1 .. A'Last(1) loop
            S := A(I, J);
            for K in A'First(1) .. J - 1 loop
               S := S - A(I, K) * A(J, K);
            end loop;
            A(I, J) := S / A(J, J);
         end loop;
      end loop;
   end Cholesky;

   function Run_One return Integer is
      Acc : Long_Float := 0.0;
   begin
      for Rep in 1 .. 6 loop
         for I in 1 .. N loop
            for J in 1 .. N loop
               A(I, J) := Long_Float(((I * 13 + J * 7 + Rep) mod 97) - 48) / 100.0;
               if I = J then
                  A(I, J) := A(I, J) + 14.0;
               end if;
               C(I, J) := Long_Float(((I + J) mod 19) - 9) / 200.0;
               if I = J then
                  C(I, J) := 10.0 + Long_Float(I) * 0.01;
               end if;
            end loop;
            B(I) := Long_Float(I) * 0.05;
         end loop;
         LU_Factor_Solve(A, B);
         Cholesky(C);
         for I in 1 .. N loop
            Acc := Acc + B(I) * 10.0 + C(I, I);
         end loop;
      end loop;
      return Integer(Acc * 100.0);
   end Run_One;
begin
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
   Text_IO.Put("BENCH=ada_lu_chol MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Dense_LU_Chol;
