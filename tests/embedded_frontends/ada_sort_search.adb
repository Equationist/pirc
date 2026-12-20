-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Embedded Ada 83 MCU Benchmark: Stanford Sort_Utilities + Search_Utilities
--   Upstream: Public Ada Library / ASE2 (1985-1988, Geoffrey O. Mendal, PD).
--   Zero-heap, zero-I/O bare-metal generic Quick_Sort, Heap_Sort, Merge_Sort,
--   and Binary_Search on structured key/payload records.

with Sort_Utilities;
with Search_Utilities;

function Ada_Sort_Search return Integer is
   type Entry_Rec is record
      Key : Integer;
      Val : Integer;
   end record;

   type Entry_Array is array (Positive range <>) of Entry_Rec;

   N : constant Positive := 160;
   Base_Arr : Entry_Array(1 .. N);
   Work     : Entry_Array(1 .. N);
   Seed     : Integer := 31337;
   Loc      : Positive := 1;
   Fnd      : Boolean := False;
   Acc      : Integer := 0;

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
begin
   for I in 1 .. N loop
      Seed := (Seed * 25173 + 13849) mod 65536;
      Base_Arr(I).Key := Seed;
      Base_Arr(I).Val := (I * 17) mod 10007;
   end loop;

   for Round in 1 .. 3 loop
      Work := Base_Arr;
      for I in 1 .. N loop
         Work(I).Key := (Work(I).Key + Round * 131) mod 65536;
      end loop;
      Sorter.Sort(Work, Sorter.Quicksort);
      Acc := (Acc * 31 + Work(1).Key + Work(N / 2).Val + Work(N).Key) mod 1000003;

      for K in 1 .. 24 loop
         Searcher.Search(
            Component       => Work((K * 7) mod N + 1),
            Search_Array    => Work,
            Location_Found  => Loc,
            Component_Found => Fnd,
            Order_Strategy  => Searcher.Ordered);
         if Fnd then
            Acc := (Acc + Loc * 3 + Work(Loc).Val) mod 1000003;
         end if;
      end loop;

      Work := Base_Arr;
      Sorter.Sort(Work, Sorter.Heapsort);
      Acc := (Acc + Work(1).Val + Work(N).Key) mod 1000003;
   end loop;

   return Acc;
end Ada_Sort_Search;
