-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Aerospace Corporation Object Code Compression (OCC)
--   Real Ada 83 space-borne MIL-STD-1750A ROM compression library (Bruce Petrick,
--   The Aerospace Corporation, 1992-1993, Public Domain; nested generic
--   Compression_Primitives -> Memory_Hash_Table).

with Text_IO;
with Calendar;
with Memory_Definition_1750a;
with Compression_Parameters;
with Compression_Instance;

procedure Bench_Occ is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   use Memory_Definition_1750a;
   use Compression_Instance;

   Buf_Len : constant Byte_Count := 8192;
   Src  : Object_Array(0 .. Buf_Len - 1);
   Comp : Object_Array(0 .. Buf_Len * 2 - 1);
   Dec  : Object_Array(0 .. Buf_Len * 2 - 1);

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   procedure Fill_Input(Seed : Integer) is
      Pat : constant array (0 .. 15) of Byte_Value :=
        (16#81#, 16#04#, 16#90#, 16#2A#, 16#4F#, 16#10#, 16#81#, 16#04#,
         16#A2#, 16#18#, 16#C0#, 16#01#, 16#74#, 16#02#, 16#81#, 16#04#);
      Idx : Integer;
   begin
      for I in 0 .. Integer(Buf_Len) - 1 loop
         if (I mod 64) < 40 then
            Idx := ((I / 64) * 3 + I + Seed) mod 16;
            Src(Byte_Location(I)) := Pat(Idx);
         else
            Src(Byte_Location(I)) := Byte_Value((I * 37 + Seed * 13 + (I / 17)) mod 256);
         end if;
      end loop;
   end Fill_Input;

   function Run_One return Integer is
      Comp_Len : Object_Count := 0;
      Dec_Len  : Object_Count := 0;
      Acc      : Integer := 0;
      Verified : Boolean := False;
      Last_B   : Object_Count := 0;
      Last_L   : Object_Count := 0;
   begin
      Compression_Instance.Initialize_Package(Compression_Parameters.Default_Options);
      Compression_Instance.Verify_Translation(Verified, Last_B, Last_L);
      if Verified then
         Acc := Acc + Integer(Last_B) + Integer(Last_L);
      end if;

      for Round in 1 .. 15 loop
         Fill_Input(Round);
         Comp_Len := 0;
         Compression_Instance.Compress_Data(
            Source_List => Src,
            Source_Head => Src'First,
            Target_List => Comp,
            Target_Tail => Comp_Len);

         Dec_Len := 0;
         Compression_Instance.Uncompress_Data(
            Source_List => Comp(Comp'First .. Comp_Len),
            Source_Head => Comp'First,
            Target_List => Dec,
            Target_Tail => Dec_Len);

         if Dec_Len /= Src'Last then
            return -2;
         end if;
         Acc := (Acc + Integer(Comp_Len) * 31 + Integer(Dec_Len)) mod 100000007;
         for I in 0 .. Integer(Buf_Len) - 1 loop
            if Dec(Byte_Location(I)) /= Src(Byte_Location(I)) then
               return -1;
            end if;
            if (I mod 16) = 0 then
               Acc := (Acc * 3 + Integer(Comp(Byte_Location(I mod Integer(Comp_Len + 1))))) mod 100000007;
            end if;
         end loop;
      end loop;
      return Acc;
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
   Text_IO.Put("BENCH=ada_occ MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Occ;
