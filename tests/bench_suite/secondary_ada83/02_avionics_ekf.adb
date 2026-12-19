-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark 02: Avionics 6-State Extended Kalman Filter + PID
--   Real aerospace guidance/control kernel exercising constrained index subtypes,
--   small dense 6x6 matrix covariance propagation, measurement updates, and
--   saturated PID actuator control loops.

with Text_IO;
with Calendar;

procedure Bench_Avionics_EKF is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   subtype State_Idx is Integer range 1 .. 6;
   subtype Meas_Idx  is Integer range 1 .. 3;
   type Vec6  is array (State_Idx) of Long_Float;
   type Vec3  is array (Meas_Idx)  of Long_Float;
   type Mat66 is array (State_Idx, State_Idx) of Long_Float;
   type Mat36 is array (Meas_Idx, State_Idx)  of Long_Float;
   type Mat63 is array (State_Idx, Meas_Idx)  of Long_Float;
   type Mat33 is array (Meas_Idx, Meas_Idx)   of Long_Float;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Clamp (V, Lo, Hi : Long_Float) return Long_Float is
   begin
      if V < Lo then return Lo;
      elsif V > Hi then return Hi;
      else return V;
      end if;
   end Clamp;

   procedure Invert_3x3 (A : in Mat33; Inv : out Mat33) is
      Det, Id : Long_Float;
   begin
      Det := A(1,1) * (A(2,2) * A(3,3) - A(2,3) * A(3,2))
           - A(1,2) * (A(2,1) * A(3,3) - A(2,3) * A(3,1))
           + A(1,3) * (A(2,1) * A(3,2) - A(2,2) * A(3,1));
      Id := 1.0 / Det;
      Inv(1,1) :=  (A(2,2) * A(3,3) - A(2,3) * A(3,2)) * Id;
      Inv(1,2) := -(A(1,2) * A(3,3) - A(1,3) * A(3,2)) * Id;
      Inv(1,3) :=  (A(1,2) * A(2,3) - A(1,3) * A(2,2)) * Id;
      Inv(2,1) := -(A(2,1) * A(3,3) - A(2,3) * A(3,1)) * Id;
      Inv(2,2) :=  (A(1,1) * A(3,3) - A(1,3) * A(3,1)) * Id;
      Inv(2,3) := -(A(1,1) * A(2,3) - A(1,3) * A(2,1)) * Id;
      Inv(3,1) :=  (A(2,1) * A(3,2) - A(2,2) * A(3,1)) * Id;
      Inv(3,2) := -(A(1,1) * A(3,2) - A(1,2) * A(3,1)) * Id;
      Inv(3,3) :=  (A(1,1) * A(2,2) - A(1,2) * A(2,1)) * Id;
   end Invert_3x3;

   function Run_One return Integer is
      Dt : constant Long_Float := 0.01;
      X  : Vec6 := (0.0, 0.0, 0.0, 1.0, 0.5, -0.2);
      P, F, FP, Pnew, KH : Mat66;
      H  : Mat36;
      PHt, K : Mat63;
      S, Sinv : Mat33;
      Y, Z : Vec3;
      Pid_Int : Vec3 := (0.0, 0.0, 0.0);
      Pid_Prev : Vec3 := (0.0, 0.0, 0.0);
      Acc : Long_Float := 0.0;
      Sum : Long_Float;
   begin
      for I in State_Idx loop
         for J in State_Idx loop
            P(I, J) := 0.0;
            F(I, J) := 0.0;
         end loop;
         P(I, I) := 1.0;
         F(I, I) := 1.0;
      end loop;
      F(1, 4) := Dt; F(2, 5) := Dt; F(3, 6) := Dt;
      for I in Meas_Idx loop
         for J in State_Idx loop
            H(I, J) := 0.0;
         end loop;
         H(I, I) := 1.0;
         H(I, I + 3) := 0.05;
      end loop;

      for Step in 1 .. 18000 loop
         -- State prediction with slight aerodynamic drag coupling
         X(1) := X(1) + X(4) * Dt;
         X(2) := X(2) + X(5) * Dt;
         X(3) := X(3) + X(6) * Dt;
         X(4) := X(4) * 0.999 + 0.02 * Long_Float(Step mod 7 - 3) * Dt;
         X(5) := X(5) * 0.999 - 0.01 * Long_Float(Step mod 5 - 2) * Dt;
         X(6) := X(6) * 0.999 + 0.015 * Long_Float(Step mod 9 - 4) * Dt;

         -- Covariance predict: P = F * P * F^T + Q
         for I in State_Idx loop
            for J in State_Idx loop
               Sum := 0.0;
               for M in State_Idx loop
                  Sum := Sum + F(I, M) * P(M, J);
               end loop;
               FP(I, J) := Sum;
            end loop;
         end loop;
         for I in State_Idx loop
            for J in State_Idx loop
               Sum := 0.0;
               for M in State_Idx loop
                  Sum := Sum + FP(I, M) * F(J, M);
               end loop;
               if I = J then
                  Sum := Sum + 0.0005;
               end if;
               Pnew(I, J) := Sum;
            end loop;
         end loop;
         P := Pnew;

         -- Measurement & innovation
         Z(1) := 10.0 + 0.001 * Long_Float(Step mod 100);
         Z(2) := -5.0 + 0.002 * Long_Float(Step mod 60);
         Z(3) :=  2.0 - 0.001 * Long_Float(Step mod 80);
         for I in Meas_Idx loop
            Sum := 0.0;
            for J in State_Idx loop
               Sum := Sum + H(I, J) * X(J);
            end loop;
            Y(I) := Z(I) - Sum;
         end loop;

         -- PHt = P * H^T; S = H * PHt + R
         for I in State_Idx loop
            for J in Meas_Idx loop
               Sum := 0.0;
               for M in State_Idx loop
                  Sum := Sum + P(I, M) * H(J, M);
               end loop;
               PHt(I, J) := Sum;
            end loop;
         end loop;
         for I in Meas_Idx loop
            for J in Meas_Idx loop
               Sum := 0.0;
               for M in State_Idx loop
                  Sum := Sum + H(I, M) * PHt(M, J);
               end loop;
               if I = J then
                  Sum := Sum + 0.05;
               end if;
               S(I, J) := Sum;
            end loop;
         end loop;
         Invert_3x3(S, Sinv);

         -- Kalman gain K = PHt * Sinv
         for I in State_Idx loop
            for J in Meas_Idx loop
               Sum := 0.0;
               for M in Meas_Idx loop
                  Sum := Sum + PHt(I, M) * Sinv(M, J);
               end loop;
               K(I, J) := Sum;
            end loop;
         end loop;

         -- State update X = X + K * Y
         for I in State_Idx loop
            Sum := 0.0;
            for J in Meas_Idx loop
               Sum := Sum + K(I, J) * Y(J);
            end loop;
            X(I) := X(I) + Sum;
         end loop;

         -- Covariance update P = (I - K*H) * P
         for I in State_Idx loop
            for J in State_Idx loop
               Sum := 0.0;
               for M in Meas_Idx loop
                  Sum := Sum + K(I, M) * H(M, J);
               end loop;
               if I = J then
                  KH(I, J) := 1.0 - Sum;
               else
                  KH(I, J) := -Sum;
               end if;
            end loop;
         end loop;
         for I in State_Idx loop
            for J in State_Idx loop
               Sum := 0.0;
               for M in State_Idx loop
                  Sum := Sum + KH(I, M) * P(M, J);
               end loop;
               Pnew(I, J) := Sum;
            end loop;
         end loop;
         P := Pnew;

         -- 3-axis saturated PID actuator command
         for A in Meas_Idx loop
            declare
               Err : Long_Float := Z(A) - X(A);
               Der : Long_Float := (Err - Pid_Prev(A)) / Dt;
               Cmd : Long_Float;
            begin
               Pid_Int(A) := Clamp(Pid_Int(A) + Err * Dt, -5.0, 5.0);
               Cmd := Clamp(1.2 * Err + 0.3 * Pid_Int(A) + 0.05 * Der, -10.0, 10.0);
               Pid_Prev(A) := Err;
               X(A + 3) := X(A + 3) + Cmd * 0.001;
               Acc := Acc + Cmd * 0.0001;
            end;
         end loop;
      end loop;

      for I in State_Idx loop
         Acc := Acc + X(I) * Long_Float(I);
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
   Text_IO.Put("BENCH=ada_ekf MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Avionics_EKF;
