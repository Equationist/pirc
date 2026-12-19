-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Embedded Ada 83 MCU Kernel:
--   3-Axis Q12 Fixed-Point PID Controller + Bounded Telemetry Ring Buffer
--   Exercises constrained range subtypes, records, arrays, enumerations,
--   in-out parameters, case dispatch, nested subprograms, and runtime checks.

function Ada_Emb_Kernel return Integer is
   subtype Axis_Idx is Integer range 0 .. 2;
   subtype Ring_Idx is Integer range 0 .. 31;
   subtype Step_Idx is Integer range 1 .. 80;
   subtype Q12_Cmd  is Integer range -4096 .. 4096;

   type Flight_Mode is (Mode_Init, Mode_Track, Mode_Damp, Mode_Hold);

   type PID_Channel is record
      Kp         : Integer;
      Ki         : Integer;
      Kd         : Integer;
      Integ      : Integer;
      Prev_Err   : Integer;
      Plant_Pos  : Integer;
      Plant_Vel  : Integer;
   end record;

   type Telemetry_Frame is record
      Seq   : Integer;
      Mode  : Flight_Mode;
      Cmd0  : Q12_Cmd;
      Cmd1  : Q12_Cmd;
      Cmd2  : Q12_Cmd;
      Tag   : Integer;
   end record;

   type PID_Bank  is array (Axis_Idx) of PID_Channel;
   type Frame_Arr is array (Ring_Idx) of Telemetry_Frame;

   type Ring_Buf is record
      Data  : Frame_Arr;
      Head  : Ring_Idx;
      Count : Integer range 0 .. 32;
   end record;

   Bank       : PID_Bank;
   Ring       : Ring_Buf;
   Mode       : Flight_Mode := Mode_Init;
   S1         : Integer := 1;
   S2         : Integer := 0;
   Gain_Num   : Integer;
   Tgt        : Integer;
   U0, U1, U2 : Q12_Cmd;
   Frame      : Telemetry_Frame;
   Slot       : Ring_Idx;

   function Clamp (V, Lo, Hi : Integer) return Integer is
   begin
      if V < Lo then
         return Lo;
      elsif V > Hi then
         return Hi;
      else
         return V;
      end if;
   end Clamp;

   procedure Mix (Val : Integer) is
      V : Integer := Val mod 65521;
   begin
      S1 := (S1 + V) mod 65521;
      S2 := (S2 + S1) mod 32749;
   end Mix;

   procedure PID_Step (Ch     : in out PID_Channel;
                       Target : in     Integer;
                       Gain_N : in     Integer;
                       Out_U  : out    Q12_Cmd) is
      Err   : Integer;
      Deriv : Integer;
      Raw_U : Integer;
      U     : Q12_Cmd;
   begin
      Err := Target - Ch.Plant_Pos;
      Ch.Integ := Clamp (Ch.Integ + Err, -16384, 16384);
      Deriv := Err - Ch.Prev_Err;
      Ch.Prev_Err := Err;

      Raw_U := (Ch.Kp * Err + Ch.Ki * Ch.Integ + Ch.Kd * Deriv) / 256;
      Raw_U := (Raw_U * Gain_N) / 8;
      U := Clamp (Raw_U, -4096, 4096);

      -- Simple damped second-order discrete plant
      Ch.Plant_Vel := Clamp (Ch.Plant_Vel + (U - Ch.Plant_Vel) / 8, -8192, 8192);
      Ch.Plant_Pos := Clamp (Ch.Plant_Pos + Ch.Plant_Vel / 4, -8192, 8192);
      Out_U := U;
   end PID_Step;

   procedure Ring_Push (R : in out Ring_Buf; F : in Telemetry_Frame) is
   begin
      R.Data (R.Head) := F;
      if R.Head = 31 then
         R.Head := 0;
      else
         R.Head := R.Head + 1;
      end if;
      if R.Count < 32 then
         R.Count := R.Count + 1;
      end if;
   end Ring_Push;

begin
   -- Initialize 3 PID axes with distinct gains
   Bank (0) := (Kp => 140, Ki => 12, Kd => 48, Integ => 0, Prev_Err => 0, Plant_Pos => 0, Plant_Vel => 0);
   Bank (1) := (Kp => 112, Ki => 9,  Kd => 36, Integ => 0, Prev_Err => 0, Plant_Pos => 256, Plant_Vel => -64);
   Bank (2) := (Kp => 168, Ki => 15, Kd => 60, Integ => 0, Prev_Err => 0, Plant_Pos => -320, Plant_Vel => 48);

   Ring.Head  := 0;
   Ring.Count := 0;
   for I in Ring_Idx loop
      Ring.Data (I) := (Seq => 0, Mode => Mode_Init, Cmd0 => 0, Cmd1 => 0, Cmd2 => 0, Tag => 0);
   end loop;

   for Step in Step_Idx loop
      -- Deterministic flight-mode transitions
      if Step <= 8 then
         Mode := Mode_Init;
      elsif Step <= 44 then
         Mode := Mode_Track;
      elsif Step <= 64 then
         Mode := Mode_Damp;
      else
         Mode := Mode_Hold;
      end if;

      case Mode is
         when Mode_Init  => Gain_Num := 4;
         when Mode_Track => Gain_Num := 8;
         when Mode_Damp  => Gain_Num := 6;
         when Mode_Hold  => Gain_Num := 5;
      end case;

      Tgt := ((Step * 137) mod 2048) - 1024;
      PID_Step (Bank (0), Tgt, Gain_Num, U0);
      PID_Step (Bank (1), -Tgt / 2 + 128, Gain_Num, U1);
      PID_Step (Bank (2), (Tgt * 3) / 4 - 96, Gain_Num, U2);

      Frame := (Seq  => Step,
                Mode => Mode,
                Cmd0 => U0,
                Cmd1 => U1,
                Cmd2 => U2,
                Tag  => (U0 * 3 + U1 * 5 + U2 * 7 + Step * 11) mod 32749);
      Ring_Push (Ring, Frame);

      if (Step mod 8) = 0 then
         for K in 0 .. 31 loop
            Slot := K;
            if Slot < Ring.Count then
               Mix (Ring.Data (Slot).Seq + Flight_Mode'Pos (Ring.Data (Slot).Mode) * 17);
               Mix (Ring.Data (Slot).Cmd0 + Ring.Data (Slot).Cmd1 * 2 + Ring.Data (Slot).Cmd2 * 3);
               Mix (Ring.Data (Slot).Tag);
            end if;
         end loop;
      end if;
   end loop;

   for A in Axis_Idx loop
      Mix (Bank (A).Plant_Pos);
      Mix (Bank (A).Plant_Vel);
      Mix (Bank (A).Integ);
   end loop;

   return S2 * 65536 + S1;
end Ada_Emb_Kernel;
