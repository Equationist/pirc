-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark 05: Air Traffic Control Radar Track Correlator & CPA Conflict Probe
--   Classic FAA / Eurocontrol Ada 83 workload: 3D alpha-beta-gamma radar tracking
--   filters over 96 aircraft tracks, nearest-neighbor plot-to-track gating, and
--   O(N^2) pairwise Closest-Point-of-Approach (CPA) separation conflict detection.

with Text_IO;
with Calendar;

procedure Bench_ATC_Radar_Track is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   Max_Tracks : constant Integer := 96;
   subtype Track_Idx is Integer range 1 .. Max_Tracks;

   type Track_Rec is record
      X, Y, Z    : Long_Float;
      Vx, Vy, Vz : Long_Float;
      Ax, Ay, Az : Long_Float;
      Active     : Boolean;
      Alert_Cnt  : Integer;
   end record;

   type Track_Table is array (Track_Idx) of Track_Rec;

   type Plot_Rec is record
      X, Y, Z : Long_Float;
   end record;

   type Plot_Table is array (Track_Idx) of Plot_Rec;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Run_One return Integer is
      Tracks : Track_Table;
      Plots  : Plot_Table;
      Dt     : constant Long_Float := 1.0;
      Alpha  : constant Long_Float := 0.45;
      Beta   : constant Long_Float := 0.12;
      Gamma  : constant Long_Float := 0.015;
      Lookahead : constant Long_Float := 45.0;
      Min_Sep_H2 : constant Long_Float := 9.0 * 9.0; -- 9 km horizontal separation^2
      Min_Sep_V  : constant Long_Float := 0.6;       -- 0.6 km vertical separation
      Conflicts  : Integer := 0;
      Matched    : Integer := 0;
      Seed       : Integer := 13579;
   begin
      -- Initialize 96 deterministic airspace tracks
      for I in Track_Idx loop
         Tracks(I).X  := Long_Float(((I * 37) mod 200) - 100);
         Tracks(I).Y  := Long_Float(((I * 53) mod 200) - 100);
         Tracks(I).Z  := 5.0 + Long_Float(I mod 12) * 0.5;
         Tracks(I).Vx := Long_Float(((I * 13) mod 17) - 8) * 0.04;
         Tracks(I).Vy := Long_Float(((I * 19) mod 17) - 8) * 0.04;
         Tracks(I).Vz := Long_Float(((I * 7)  mod 5)  - 2) * 0.005;
         Tracks(I).Ax := 0.0;
         Tracks(I).Ay := 0.0;
         Tracks(I).Az := 0.0;
         Tracks(I).Active := True;
         Tracks(I).Alert_Cnt := 0;
      end loop;

      for Sweep in 1 .. 220 loop
         -- 1. Predict tracks forward and synthesize noisy radar plots
         for I in Track_Idx loop
            Tracks(I).X := Tracks(I).X + Tracks(I).Vx * Dt + 0.5 * Tracks(I).Ax * Dt * Dt;
            Tracks(I).Y := Tracks(I).Y + Tracks(I).Vy * Dt + 0.5 * Tracks(I).Ay * Dt * Dt;
            Tracks(I).Z := Tracks(I).Z + Tracks(I).Vz * Dt + 0.5 * Tracks(I).Az * Dt * Dt;
            Tracks(I).Vx := Tracks(I).Vx + Tracks(I).Ax * Dt;
            Tracks(I).Vy := Tracks(I).Vy + Tracks(I).Ay * Dt;
            Tracks(I).Vz := Tracks(I).Vz + Tracks(I).Az * Dt;

            Seed := (Seed * 11035 + 12345) mod 65536;
            declare
               Nx : constant Long_Float := Long_Float((Seed mod 21) - 10) * 0.015;
               Ny : constant Long_Float := Long_Float(((Seed / 23) mod 21) - 10) * 0.015;
               Nz : constant Long_Float := Long_Float(((Seed / 47) mod 11) - 5) * 0.004;
               P_Idx : constant Track_Idx := ((I + Sweep * 7) mod Max_Tracks) + 1;
            begin
               Plots(P_Idx).X := Tracks(I).X + Nx;
               Plots(P_Idx).Y := Tracks(I).Y + Ny;
               Plots(P_Idx).Z := Tracks(I).Z + Nz;
            end;
         end loop;

         -- 2. Nearest-neighbor radar plot correlation + alpha-beta-gamma update
         for I in Track_Idx loop
            declare
               Best_D2 : Long_Float := 1.0E18;
               Best_P  : Track_Idx  := 1;
               Dx, Dy, Dz, D2 : Long_Float;
            begin
               for P in Track_Idx loop
                  Dx := Plots(P).X - Tracks(I).X;
                  Dy := Plots(P).Y - Tracks(I).Y;
                  Dz := Plots(P).Z - Tracks(I).Z;
                  D2 := Dx * Dx + Dy * Dy + Dz * Dz * 4.0;
                  if D2 < Best_D2 then
                     Best_D2 := D2;
                     Best_P  := P;
                  end if;
               end loop;

               if Best_D2 < 2.0 then
                  Matched := Matched + 1;
                  Dx := Plots(Best_P).X - Tracks(I).X;
                  Dy := Plots(Best_P).Y - Tracks(I).Y;
                  Dz := Plots(Best_P).Z - Tracks(I).Z;
                  Tracks(I).X  := Tracks(I).X  + Alpha * Dx;
                  Tracks(I).Y  := Tracks(I).Y  + Alpha * Dy;
                  Tracks(I).Z  := Tracks(I).Z  + Alpha * Dz;
                  Tracks(I).Vx := Tracks(I).Vx + (Beta / Dt) * Dx;
                  Tracks(I).Vy := Tracks(I).Vy + (Beta / Dt) * Dy;
                  Tracks(I).Vz := Tracks(I).Vz + (Beta / Dt) * Dz;
                  Tracks(I).Ax := Tracks(I).Ax + (2.0 * Gamma / (Dt * Dt)) * Dx;
                  Tracks(I).Ay := Tracks(I).Ay + (2.0 * Gamma / (Dt * Dt)) * Dy;
                  Tracks(I).Az := Tracks(I).Az + (2.0 * Gamma / (Dt * Dt)) * Dz;
               end if;
            end;
         end loop;

         -- 3. Pairwise Closest Point of Approach (CPA) conflict probe
         for I in 1 .. Max_Tracks - 1 loop
            for K in I + 1 .. Max_Tracks loop
               declare
                  Rx  : constant Long_Float := Tracks(K).X - Tracks(I).X;
                  Ry  : constant Long_Float := Tracks(K).Y - Tracks(I).Y;
                  Rz  : constant Long_Float := Tracks(K).Z - Tracks(I).Z;
                  Rvx : constant Long_Float := Tracks(K).Vx - Tracks(I).Vx;
                  Rvy : constant Long_Float := Tracks(K).Vy - Tracks(I).Vy;
                  Rvz : constant Long_Float := Tracks(K).Vz - Tracks(I).Vz;
                  V2  : constant Long_Float := Rvx * Rvx + Rvy * Rvy;
                  Tcpa, Cx, Cy, Cz, Dh2 : Long_Float;
               begin
                  if V2 > 1.0E-9 then
                     Tcpa := -(Rx * Rvx + Ry * Rvy) / V2;
                     if Tcpa < 0.0 then
                        Tcpa := 0.0;
                     elsif Tcpa > Lookahead then
                        Tcpa := Lookahead;
                     end if;
                  else
                     Tcpa := 0.0;
                  end if;
                  Cx := Rx + Rvx * Tcpa;
                  Cy := Ry + Rvy * Tcpa;
                  Cz := Rz + Rvz * Tcpa;
                  Dh2 := Cx * Cx + Cy * Cy;
                  if Dh2 < Min_Sep_H2 and then abs Cz < Min_Sep_V then
                     Conflicts := Conflicts + 1;
                     Tracks(I).Alert_Cnt := Tracks(I).Alert_Cnt + 1;
                     Tracks(K).Alert_Cnt := Tracks(K).Alert_Cnt + 1;
                  end if;
               end;
            end loop;
         end loop;
      end loop;

      declare
         Pos_Sum : Long_Float := 0.0;
         Alerts  : Integer := 0;
      begin
         for I in Track_Idx loop
            Pos_Sum := Pos_Sum + Tracks(I).X * 0.1 + Tracks(I).Y * 0.1 + Tracks(I).Z;
            Alerts  := Alerts + Tracks(I).Alert_Cnt;
         end loop;
         return (Matched * 3 + Conflicts * 7 + Alerts + Integer(Pos_Sum)) mod 1000000007;
      end;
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
   Text_IO.Put("BENCH=ada_atc_radar MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_ATC_Radar_Track;
