-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Roger Lee / Art Adamson MATRIX_PACKAGE
--   (1984-1991, Naval Air Development Center, SIMTEL20 Public Ada Library,
--   Restrictions on use or distribution: NONE).
--   Exercises Gauss-Jordan matrix inversion with complete pivoting (A**(-1)),
--   matrix powers (A**2), dense matmul, transpose, block MAT4MULT, vector
--   dot/cross products, and 2D MATR2T geometric transforms.

with Text_IO;
with Calendar;
with MATRIX_PACKAGE;

procedure Bench_Matrix is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   use MATRIX_PACKAGE;

   N : constant Integer := 36;
   NH : constant Integer := N / 2;

   A0 : MATRIX(1 .. N, 1 .. N);
   B0 : MATRIX(1 .. N, 1 .. N);
   UL, UR, BL, BR : MATRIX(1 .. NH, 1 .. NH);
   V0 : VECTOR(1 .. N);
   P0 : MATR2T(1 .. 64);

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
         V0(I) := Float(((I * 11) mod 23) - 11) * 0.05;
         for K in 1 .. N loop
            A0(I, K) := Float(((I * 13 + K * 7) mod 29) - 14) * 0.015;
            B0(I, K) := Float(((I * 5 - K * 17) mod 23) - 11) * 0.015;
         end loop;
         A0(I, I) := A0(I, I) + 6.5;
         B0(I, I) := B0(I, I) + 4.5;
      end loop;

      for I in 1 .. NH loop
         for K in 1 .. NH loop
            UL(I, K) := A0(I, K);
            UR(I, K) := A0(I, K + NH);
            BL(I, K) := A0(I + NH, K);
            BR(I, K) := A0(I + NH, K + NH);
         end loop;
      end loop;

      for I in P0'Range loop
         P0(I) := (Float(((I * 7) mod 19) - 9) * 0.1 + 0.5,
                   Float(((I * 13) mod 17) - 8) * 0.1 + 0.3);
      end loop;
   end Init_Data;

   function Run_One return Integer is
      A, Inv, Prod, AT_M : MATRIX(1 .. N, 1 .. N);
      X, Y, Z : VECTOR(1 .. N);
      U3, V3, W3 : VEC3T;
      M2 : MATR2T(1 .. 64) := P0;
      Dir : VEC2T := (0.6, 0.8);
      Dots : VECTOR(1 .. 64);
      Acc : Long_Float := 0.0;
   begin
      X := V0;
      for Rep in 1 .. 60 loop
         A := A0 + (0.02 * Float(Rep)) * B0;
         Inv := A ** (-1);
         AT_M := TRANSPOSE(B0);
         Prod := Inv * AT_M;
         Y := Prod * X;
         Z := mat4mult(UL, UR, BL, BR, Y);
         Acc := Acc + Long_Float(Y * Z) * 0.05;

         if (Rep mod 3) = 0 then
            Prod := B0 ** 2;
            Y := X * Prod;
            Acc := Acc + Long_Float(Y * V0) * 0.01;
         end if;

         U3 := (X(1) + 1.0, X(2) - 0.5, X(3) + 0.25);
         V3 := (Z(1) - 0.3, Z(2) + 0.7, Z(3) - 0.1);
         W3 := U3 ** V3;
         Acc := Acc + Long_Float(W3(1) + W3(2) + W3(3));

         M2 := JCROSS(M2);
         Dots := Dir * M2;
         Acc := Acc + Long_Float(Dots(1) + Dots(32) + Dots(64)) * 0.1;
         Dir := ROTX(ROTY(Dir));
         Acc := Acc + Long_Float(aXbDOTj(Dir, M2(1))) * 0.1;

         X := 0.5 * X + 0.05 * Y;
      end loop;
      return Integer(Acc * 10.0);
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
   Text_IO.Put("BENCH=ada_matrix MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Matrix;
