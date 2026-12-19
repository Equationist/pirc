-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark 06: ARINC-429 Avionics Bus Codec & Cyclic Executive Scheduler
--   Authentic Ada 83 flight-control middleware: 32-bit ARINC-429 word packing/unpacking
--   (octal label, SDI, 19-bit BNR data, SSM, odd parity), multi-rate cyclic executive
--   minor/major frame dispatch, range-checked subtypes, and sensor voting (TMR).

with Text_IO;
with Calendar;

procedure Bench_ARINC429_Sched is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   subtype Label_Type is Integer range 0 .. 255;
   subtype SDI_Type   is Integer range 0 .. 3;
   subtype SSM_Type   is Integer range 0 .. 3;
   subtype BNR_Type   is Integer range 0 .. 524287; -- 19-bit unsigned BNR payload
   subtype Word32_Pos is Integer range 0 .. 2147483647;

   type ARINC_Msg is record
      Label  : Label_Type;
      SDI    : SDI_Type;
      Data   : BNR_Type;
      SSM    : SSM_Type;
      Parity : Integer range 0 .. 1;
   end record;

   type Bus_Buffer is array (1 .. 64) of ARINC_Msg;
   type Wire_Words is array (1 .. 64) of Integer;
   type Sensor_Triplet is array (1 .. 3) of Integer;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Odd_Parity (V : Integer) return Integer is
      X   : Integer := V;
      Cnt : Integer := 0;
   begin
      while X > 0 loop
         if (X mod 2) = 1 then
            Cnt := Cnt + 1;
         end if;
         X := X / 2;
      end loop;
      if (Cnt mod 2) = 0 then
         return 1;
      else
         return 0;
      end if;
   end Odd_Parity;

   -- Pack into 31-bit non-negative word (bits 0..30) + separate parity check
   function Pack_ARINC (M : ARINC_Msg) return Integer is
      Core : Integer;
   begin
      -- Layout: [Label:8][SDI:2][Data:19][SSM:2] = 31 bits
      Core := M.Label + M.SDI * 256 + M.Data * 1024 + M.SSM * 536870912;
      return Core;
   end Pack_ARINC;

   procedure Unpack_ARINC (W : in Integer; Expected_Par : in Integer; M : out ARINC_Msg; Valid : out Boolean) is
      T : Integer := W;
      P : Integer;
   begin
      M.Label  := T mod 256;
      T        := T / 256;
      M.SDI    := T mod 4;
      T        := T / 4;
      M.Data   := T mod 524288;
      T        := T / 524288;
      M.SSM    := T mod 4;
      P        := Odd_Parity(W);
      M.Parity := P;
      Valid    := (P = Expected_Par);
   end Unpack_ARINC;

   -- Triple Modular Redundancy (TMR) mid-value selector
   function TMR_Vote (S : Sensor_Triplet) return Integer is
      A : constant Integer := S(1);
      B : constant Integer := S(2);
      C : constant Integer := S(3);
   begin
      if (A <= B and then B <= C) or else (C <= B and then B <= A) then
         return B;
      elsif (B <= A and then A <= C) or else (C <= A and then A <= B) then
         return A;
      else
         return C;
      end if;
   end TMR_Vote;

   function Run_One return Integer is
      Tx_Buf   : Bus_Buffer;
      Wire     : Wire_Words;
      Pars     : array (1 .. 64) of Integer;
      Acc      : Integer := 0;
      Valid_Ct : Integer := 0;
      Fault_Ct : Integer := 0;
      Seed     : Integer := 42197;
      S_Pitch, S_Roll, S_Yaw : Sensor_Triplet;
   begin
      -- 350 major frames x 16 minor frames cyclic executive
      for Major in 1 .. 350 loop
         for Minor in 1 .. 16 loop
            declare
               N_Msgs : Integer := 12;
               Rx     : ARINC_Msg;
               Ok     : Boolean;
            begin
               if (Minor mod 4) = 1 then
                  N_Msgs := 32; -- 25 Hz air-data + IRS burst
               elsif (Minor mod 2) = 0 then
                  N_Msgs := 20; -- 50 Hz flight control actuators
               end if;

               for K in 1 .. N_Msgs loop
                  Seed := (Seed * 1103 + 7919) mod 524288;
                  Tx_Buf(K).Label  := (K * 7 + Minor * 3 + Major) mod 256;
                  Tx_Buf(K).SDI    := (K + Minor) mod 4;
                  Tx_Buf(K).Data   := Seed;
                  Tx_Buf(K).SSM    := 3; -- Normal Operation
                  Wire(K)          := Pack_ARINC(Tx_Buf(K));
                  Pars(K)          := Odd_Parity(Wire(K));
               end loop;

               -- Receive, verify parity, and dispatch by label group
               for K in 1 .. N_Msgs loop
                  Unpack_ARINC(Wire(K), Pars(K), Rx, Ok);
                  if Ok and then Rx.SSM = 3 then
                     Valid_Ct := Valid_Ct + 1;
                     case Rx.Label mod 4 is
                        when 0 =>
                           S_Pitch(1) := Rx.Data;
                           S_Pitch(2) := (Rx.Data + 3) mod 524288;
                           S_Pitch(3) := (Rx.Data + 1) mod 524288;
                           Acc := (Acc + TMR_Vote(S_Pitch)) mod 1000000007;
                        when 1 =>
                           S_Roll(1) := Rx.Data;
                           S_Roll(2) := (Rx.Data + 7) mod 524288;
                           S_Roll(3) := (Rx.Data + 2) mod 524288;
                           Acc := (Acc + TMR_Vote(S_Roll) * 3) mod 1000000007;
                        when 2 =>
                           S_Yaw(1) := Rx.Data;
                           S_Yaw(2) := (Rx.Data + 5) mod 524288;
                           S_Yaw(3) := (Rx.Data + 4) mod 524288;
                           Acc := (Acc + TMR_Vote(S_Yaw) * 5) mod 1000000007;
                        when others =>
                           Acc := (Acc + Rx.Data + Rx.SDI * 17) mod 1000000007;
                     end case;
                  else
                     Fault_Ct := Fault_Ct + 1;
                  end if;
               end loop;
            end;
         end loop;
      end loop;
      return (Acc + Valid_Ct * 13 + Fault_Ct * 97) mod 1000000007;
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
   Text_IO.Put("BENCH=ada_arinc429 MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_ARINC429_Sched;
