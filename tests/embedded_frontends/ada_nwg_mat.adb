-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Embedded Ada 83 MCU Benchmark: ISO/SIGAda Numerics Working Group Generic_Real_Types
--   Upstream: Public Ada Library / ASE2 (Rolf Ebert 1992, Public Domain).
--   Zero-heap, zero-I/O bare-metal generic IEEE-754 single-precision Float
--   vector & matrix algebra (matrix multiply, transpose, matvec, dot product).

with Generic_Real_Types;

function Ada_Nwg_Mat return Integer is
   package RT is new Generic_Real_Types(Float);
   use RT;

   N  : constant Integer := 12;
   A0 : Real_Matrix(1 .. N, 1 .. N);
   B0 : Real_Matrix(1 .. N, 1 .. N);
   C  : Real_Matrix(1 .. N, 1 .. N);
   BT : Real_Matrix(1 .. N, 1 .. N);
   V0 : Real_Vector(1 .. N);
   X  : Real_Vector(1 .. N);
   Y  : Real_Vector(1 .. N);
   Acc : Float := 0.0;
   Dot : Float;
   S1  : Integer := 1;
   S2  : Integer := 0;
   Qi  : Integer;
begin
   for I in 1 .. N loop
      V0(I) := Float((I * 7) mod 19 - 9) * 0.05;
      for K in 1 .. N loop
         A0(I, K) := Float(((I * 13 + K * 5) mod 29) - 14) * 0.02;
         B0(I, K) := Float(((I * 3 - K * 11) mod 23) - 11) * 0.02;
      end loop;
      A0(I, I) := A0(I, I) + 1.5;
      B0(I, I) := B0(I, I) + 1.2;
   end loop;

   X  := V0;
   BT := Transpose(B0);
   for Rep in 1 .. 6 loop
      C   := A0 * BT + 0.01 * Float(Rep) * Identity_Matrix(N);
      Y   := C * X;
      Dot := Y * V0;
      Acc := Acc + Dot;
      X   := (0.5 * X + 0.01 * Y) / (1.0 + abs(Dot) * 0.001);
      Qi  := Integer(abs(Dot) * 1000.0);
      S1  := (S1 + (Qi mod 65521)) mod 65521;
      S2  := (S2 + S1) mod 32749;
   end loop;

   Qi := Integer(abs(Acc) * 100.0);
   S1 := (S1 + (Qi mod 65521)) mod 65521;
   S2 := (S2 + S1) mod 32749;
   return S2 * 65536 + S1;
end Ada_Nwg_Mat;
