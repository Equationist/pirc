-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Stanford Sort_Utilities & Search_Utilities
--   (1985-1988, Geoffrey O. Mendal, Stanford Univ, Public Domain)
--   Real generic Ada 83 sorting (Quicksort, Heapsort, Merge_Sort, Bsort)
--   and ordered binary searching on structured key/payload records.

with Text_IO;
with Calendar;
with Sort_Utilities;
with Search_Utilities;

procedure Bench_Sort_Search is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   type Entry_Rec is record
      Key : Integer;
      Val : Integer;
   end record;

   type Entry_Array is array (Positive range <>) of Entry_Rec;

   N : constant Positive := 2500;
   Base_Arr : Entry_Array(1 .. N);

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Entry_Less (L, R : in Entry_Rec) return Boolean;
   function Entry_Eq (L, R : in Entry_Rec) return Boolean;

   package Sorter is new Sort_Utilities(
      Component_Type => Entry_Rec,
      Index_Type     => Positive,
      Array_Type     => Entry_Array,
      "<"            => Entry_Less,
      Equal          => Entry_Eq);

   package Searcher is new Search_Utilities(
      Component_Type => Entry_Rec,
      Index_Type     => Positive,
      Array_Type     => Entry_Array,
      "<"            => Entry_Less,
      "="            => Entry_Eq);

   function Entry_Less (L, R : in Entry_Rec) return Boolean is
   begin
      if L.Key /= R.Key then
         return L.Key < R.Key;
      end if;
      return L.Val < R.Val;
   end Entry_Less;

   function Entry_Eq (L, R : in Entry_Rec) return Boolean is
   begin
      return L.Key = R.Key and then L.Val = R.Val;
   end Entry_Eq;

   procedure Init_Data is
      Seed : Integer := 31337;
   begin
      for I in 1 .. N loop
         Seed := (Seed * 25173 + 13849) mod 65536;
         Base_Arr(I).Key := Seed;
         Base_Arr(I).Val := (I * 17) mod 10007;
      end loop;
   end Init_Data;

   function Run_One return Integer is
      Work : Entry_Array(1 .. N);
      Loc  : Positive := 1;
      Fnd  : Boolean := False;
      Acc  : Integer := 0;
      Algs : constant array (1 .. 4) of Sorter.Sort_Algorithm_Type :=
        (Sorter.Quicksort, Sorter.Recursive_Quicksort, Sorter.Heapsort, Sorter.Merge_Sort);
   begin
      for Round in 1 .. 4 loop
         for A in Algs'Range loop
            Work := Base_Arr;
            Sorter.Sort(Work, Algs(A));
            -- Verify ordering & binary search probes
            for Q in 1 .. 200 loop
               Searcher.Search(
                  Component       => Base_Arr((Q * 11 + Round) mod N + 1),
                  Search_Array    => Work,
                  Location_Found  => Loc,
                  Component_Found => Fnd,
                  Order_Strategy  => Searcher.Ordered);
               if Fnd then
                  Acc := (Acc + Loc + Work(Loc).Val) mod 1000000007;
               end if;
            end loop;
            Acc := (Acc + Work(1).Key + Work(N / 2).Key + Work(N).Key) mod 1000000007;
         end loop;
      end loop;
      return Acc;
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
   Text_IO.Put("BENCH=ada_sort_search MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Sort_Search;
