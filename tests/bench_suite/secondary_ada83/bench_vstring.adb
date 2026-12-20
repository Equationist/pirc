-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Rational Software Corp Vstring Library (1988-1990)
--   Real 17-unit production Ada 83 variable-length string library: heap allocation,
--   Assign/Append/Prepend, case folding, breakset tokenization (Vstring_Scan),
--   comparison, and Vstring_Hash.

with Text_IO;
with Calendar;
with Vstring_Type;
with Vstring_Heap;
with Vstring_Query;
with Vstring_Assign;
with Vstring_Compare;
with Vstring_Equal;
with Vstring_Hash;
with Vstring_Scan;

procedure Bench_Vstring is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   use Vstring_Type;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Run_One return Integer is
      Line : Vstring := Vstring_Heap.New_Vstring(256);
      Tok  : Vstring := Vstring_Heap.New_Vstring(128);
      Out_S : Vstring := Vstring_Heap.New_Vstring(256);
      Brk  : Vstring_Scan.Breakset := (others => Vstring_Scan.Sa_Transfer);
      Bch  : Character := Ascii.Nul;
      Acc  : Integer := 0;
      H    : Natural;
      Cmp  : Vstring_Compare.Result_Type;
   begin
      Brk(' ') := Vstring_Scan.Sa_Skip_Break;
      Brk(',') := Vstring_Scan.Sa_Skip_Break;
      Brk('=') := Vstring_Scan.Sa_Skip_Break;
      Brk(';') := Vstring_Scan.Sa_Skip_Break;

      for Round in 1 .. 10000 loop
         Vstring_Assign.Assign(Line, "node=Alpha_01, status=ACTIVE, rate=4250; ");
         Vstring_Assign.Append(Line, "mode=Nominal, tag=Telemetry_Frame;");
         Vstring_Assign.Prepend(Line, "HDR ");

         Vstring_Query.Empty_Vstring(Out_S);
         while Vstring_Query.Length(Line) > 0 loop
            Vstring_Scan.Scan(Tok, Line, Brk, Bch);
            if Vstring_Query.Length(Tok) > 0 then
               H := Vstring_Hash(Tok.all);
               Acc := (Acc + Integer(H mod 65521) + Vstring_Query.Length(Tok)) mod 1000000007;
               if Vstring_Query.Length_Left(Out_S) > Vstring_Query.Length(Tok) + 1 then
                  Vstring_Assign.Append(Out_S, Tok);
                  Vstring_Assign.Append(Out_S, ':');
               end if;
            end if;
         end loop;

         Cmp := Vstring_Compare.Compare(Out_S, "HDR:");
         if not Vstring_Equal.Equal(Out_S, Tok) then
            Acc := (Acc + Integer(Cmp) + Vstring_Query.Length(Out_S)) mod 1000000007;
         end if;
      end loop;

      Vstring_Heap.Free_Vstring(Line);
      Vstring_Heap.Free_Vstring(Tok);
      Vstring_Heap.Free_Vstring(Out_S);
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
   Text_IO.Put("BENCH=ada_vstring MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Vstring;
