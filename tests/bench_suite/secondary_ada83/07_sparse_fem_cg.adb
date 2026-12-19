-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark 07: Structural Finite-Element Sparse CSR Conjugate Gradient Solver
--   Classic aerospace/defense numerical Ada 83 workload: assembles a 2D 9-point
--   stiffness matrix in Compressed Sparse Row (CSR) format over a 64x64 mesh
--   (4096 DOFs, ~36K nonzeros) and solves via Jacobi-preconditioned Conjugate Gradient.

with Text_IO;
with Calendar;

procedure Bench_Sparse_FEM_CG is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   Grid_N : constant Integer := 64;
   N_Dof  : constant Integer := Grid_N * Grid_N;
   Max_Nz : constant Integer := N_Dof * 9;

   type Int_Vec is array (Integer range <>) of Integer;
   type Flt_Vec is array (Integer range <>) of Long_Float;

   Row_Ptr : Int_Vec(1 .. N_Dof + 1);
   Col_Idx : Int_Vec(1 .. Max_Nz);
   Val     : Flt_Vec(1 .. Max_Nz);
   Diag_Inv : Flt_Vec(1 .. N_Dof);
   B_Vec   : Flt_Vec(1 .. N_Dof);
   X_Vec   : Flt_Vec(1 .. N_Dof);
   R_Vec   : Flt_Vec(1 .. N_Dof);
   Z_Vec   : Flt_Vec(1 .. N_Dof);
   P_Vec   : Flt_Vec(1 .. N_Dof);
   Ap_Vec  : Flt_Vec(1 .. N_Dof);

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   procedure Assemble_CSR is
      Nz  : Integer := 0;
      Row : Integer := 0;
   begin
      for Iy in 1 .. Grid_N loop
         for Ix in 1 .. Grid_N loop
            Row := (Iy - 1) * Grid_N + Ix;
            Row_Ptr(Row) := Nz + 1;
            for Dy in Integer range -1 .. 1 loop
               for Dx in Integer range -1 .. 1 loop
                  if Ix + Dx >= 1 and then Ix + Dx <= Grid_N and then
                     Iy + Dy >= 1 and then Iy + Dy <= Grid_N
                  then
                     Nz := Nz + 1;
                     Col_Idx(Nz) := (Iy + Dy - 1) * Grid_N + (Ix + Dx);
                     if Dx = 0 and then Dy = 0 then
                        Val(Nz) := 8.5 + 0.01 * Long_Float((Ix + Iy) mod 13);
                        Diag_Inv(Row) := 1.0 / Val(Nz);
                     elsif Dx = 0 or else Dy = 0 then
                        Val(Nz) := -1.0;
                     else
                        Val(Nz) := -0.25;
                     end if;
                  end if;
               end loop;
            end loop;
            B_Vec(Row) := Long_Float(((Ix * 17 + Iy * 31) mod 100) - 50) * 0.02;
         end loop;
      end loop;
      Row_Ptr(N_Dof + 1) := Nz + 1;
   end Assemble_CSR;

   procedure CSR_MatVec (X : in Flt_Vec; Y : out Flt_Vec) is
      Sum : Long_Float;
   begin
      for I in 1 .. N_Dof loop
         Sum := 0.0;
         for K in Row_Ptr(I) .. Row_Ptr(I + 1) - 1 loop
            Sum := Sum + Val(K) * X(Col_Idx(K));
         end loop;
         Y(I) := Sum;
      end loop;
   end CSR_MatVec;

   function Dot (A, B : Flt_Vec) return Long_Float is
      S : Long_Float := 0.0;
   begin
      for I in A'Range loop
         S := S + A(I) * B(I);
      end loop;
      return S;
   end Dot;

   function Run_One return Integer is
      Rz_Old, Rz_New, P_Ap, Alpha, Beta, Acc : Long_Float;
   begin
      Acc := 0.0;
      for Solve in 1 .. 6 loop
         for I in 1 .. N_Dof loop
            X_Vec(I) := 0.0;
            R_Vec(I) := B_Vec(I) * (1.0 + 0.05 * Long_Float(Solve));
            Z_Vec(I) := Diag_Inv(I) * R_Vec(I);
            P_Vec(I) := Z_Vec(I);
         end loop;
         Rz_Old := Dot(R_Vec, Z_Vec);

         for It in 1 .. 60 loop
            CSR_MatVec(P_Vec, Ap_Vec);
            P_Ap := Dot(P_Vec, Ap_Vec);
            exit when P_Ap <= 1.0E-24;
            Alpha := Rz_Old / P_Ap;
            for I in 1 .. N_Dof loop
               X_Vec(I) := X_Vec(I) + Alpha * P_Vec(I);
               R_Vec(I) := R_Vec(I) - Alpha * Ap_Vec(I);
               Z_Vec(I) := Diag_Inv(I) * R_Vec(I);
            end loop;
            Rz_New := Dot(R_Vec, Z_Vec);
            exit when Rz_New < 1.0E-16;
            Beta := Rz_New / Rz_Old;
            for I in 1 .. N_Dof loop
               P_Vec(I) := Z_Vec(I) + Beta * P_Vec(I);
            end loop;
            Rz_Old := Rz_New;
         end loop;

         for I in 1 .. N_Dof loop
            if (I mod 16) = 1 then
               Acc := Acc + X_Vec(I);
            end if;
         end loop;
      end loop;
      return Integer(Acc * 10000.0);
   end Run_One;
begin
   Assemble_CSR;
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
   Text_IO.Put("BENCH=ada_sparse_fem MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Sparse_FEM_CG;
