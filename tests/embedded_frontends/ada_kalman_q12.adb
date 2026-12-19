-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Embedded Ada 83 MCU Kernel 3:
--   Fixed-Point Q12 4-State IMU Attitude Filter + Saturation & Mode Watchdog
--   Exercises constrained 2D matrix subtypes, fixed-point Q12 covariance
--   propagation (P = F*P*F^T + Q), innovation update, and range checks.

function Ada_Kalman_Q12 return Integer is
   subtype S_Idx is Integer range 1 .. 4;
   subtype Q12   is Integer range -32768 .. 32767;

   type Vec4  is array (S_Idx) of Integer;
   type Mat44 is array (S_Idx, S_Idx) of Integer;

   X    : Vec4  := (1 => 512, 2 => -256, 3 => 64, 4 => -32);
   P, F, FP, Pnew : Mat44;
   S1   : Integer := 1;
   S2   : Integer := 0;
   Seed : Integer := 27183;

   function Clamp (V, Lo, Hi : Integer) return Integer is
   begin
      if V < Lo then return Lo;
      elsif V > Hi then return Hi;
      else return V;
      end if;
   end Clamp;

   procedure Mix (Val : Integer) is
      V : Integer := Val mod 65521;
   begin
      S1 := (S1 + V) mod 65521;
      S2 := (S2 + S1) mod 32749;
   end Mix;

begin
   for I in S_Idx loop
      for J in S_Idx loop
         P (I, J) := 0;
         F (I, J) := 0;
      end loop;
      P (I, I) := 4096;
      F (I, I) := 4096;
   end loop;
   -- State transition dt = 1/16 in Q12 (= 256), mild damping on rates
   F (1, 3) := 256;
   F (2, 4) := 256;
   F (3, 3) := 3968;
   F (4, 4) := 3968;

   for Step in 1 .. 64 loop
      Seed := (Seed * 1103 + 7919) mod 65521;

      -- 1. Predict state: X = F * X (Q12)
      declare
         Xn : Vec4;
         Acc : Integer;
      begin
         for I in S_Idx loop
            Acc := 0;
            for J in S_Idx loop
               Acc := Acc + (F (I, J) * X (J)) / 4096;
            end loop;
            Xn (I) := Clamp (Acc, -16384, 16384);
         end loop;
         X := Xn;
      end;

      -- 2. Predict covariance: FP = F * P, Pnew = FP * F^T + Q
      for I in S_Idx loop
         for J in S_Idx loop
            declare
               Acc : Integer := 0;
            begin
               for K in S_Idx loop
                  Acc := Acc + (F (I, K) * P (K, J)) / 4096;
               end loop;
               FP (I, J) := Clamp (Acc, -32768, 32767);
            end;
         end loop;
      end loop;

      for I in S_Idx loop
         for J in S_Idx loop
            declare
               Acc : Integer := 0;
            begin
               for K in S_Idx loop
                  Acc := Acc + (FP (I, K) * F (J, K)) / 4096;
               end loop;
               if I = J then
                  Acc := Acc + 48; -- process noise Q
               end if;
               Pnew (I, J) := Clamp (Acc, -32768, 32767);
            end;
         end loop;
      end loop;
      P := Pnew;

      -- 3. Scalar sequential measurement updates on channels 1 & 2
      for M in 1 .. 2 loop
         declare
            Z_Meas : constant Integer := ((Seed * (M + 2) + Step * 53) mod 2048) - 1024;
            Innov  : constant Integer := Z_Meas - X (M);
            Den    : Integer := P (M, M) + 512;
            Gain   : Vec4;
         begin
            if Den < 64 then Den := 64; end if;
            for I in S_Idx loop
               Gain (I) := Clamp ((P (I, M) * 4096) / Den, -4096, 4096);
               X (I) := Clamp (X (I) + (Gain (I) * Innov) / 4096, -16384, 16384);
            end loop;
            for I in S_Idx loop
               for J in S_Idx loop
                  P (I, J) := Clamp (P (I, J) - (Gain (I) * P (M, J)) / 4096, -32768, 32767);
               end loop;
            end loop;
         end;
      end loop;

      for I in S_Idx loop
         Mix (X (I) + 16384);
      end loop;
   end loop;

   for I in S_Idx loop
      Mix (P (I, I) + 32768);
   end loop;

   return S2 * 65536 + S1;
end Ada_Kalman_Q12;
