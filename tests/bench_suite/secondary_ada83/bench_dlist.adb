-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Richard Conn Double_List_With_Sort (1988, SIMTEL20)
--   Real 1,800-LOC Ada 83 generic doubly-linked list & in-place list Quicksort
--   (append, insert, bidirectional walk, ascending/descending quicksort, delete).

with Text_IO;
with Calendar;
with Double_List_With_Sort;

procedure Bench_Dlist is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   type Item_Rec is record
      Key : Integer;
      Val : Integer;
   end record;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Item_Less (L, R : in Item_Rec) return Boolean;
   function Item_Greater (L, R : in Item_Rec) return Boolean;

   package Item_List is new Double_List_With_Sort(
      ELEMENT_OBJECT => Item_Rec,
      "<"            => Item_Less,
      ">"            => Item_Greater);

   function Item_Less (L, R : in Item_Rec) return Boolean is
   begin
      if L.Key /= R.Key then
         return L.Key < R.Key;
      end if;
      return L.Val < R.Val;
   end Item_Less;

   function Item_Greater (L, R : in Item_Rec) return Boolean is
   begin
      if L.Key /= R.Key then
         return L.Key > R.Key;
      end if;
      return L.Val > R.Val;
   end Item_Greater;

   function Run_One return Integer is
      L    : Item_List.LIST_ID;
      It   : Item_Rec;
      Seed : Integer := 7717;
      Acc  : Integer := 0;
   begin
      for Round in 1 .. 60 loop
         Item_List.INITIALIZE(L);
         for I in 1 .. 600 loop
            Seed := (Seed * 25173 + 13849) mod 65536;
            It.Key := Seed;
            It.Val := I * 5 + Round;
            Item_List.APPEND_ELEMENT(L, It);
         end loop;

         -- Exercise delete on 40 elements before sorting
         Item_List.GOTO_FIRST(L);
         for I in 1 .. 40 loop
            Item_List.DELETE_ELEMENT(L);
         end loop;

         -- In-place ascending quicksort on doubly-linked list
         Item_List.QUICK_SORT(L, Item_List.ASCENDING);

         -- Forward scan using IS_END idiom
         Item_List.GOTO_FIRST(L);
         while not Item_List.IS_END(L) loop
            It := Item_List.CURRENT_ELEMENT(L);
            Acc := (Acc + It.Key + It.Val) mod 100000007;
            Item_List.ADVANCE(L);
         end loop;

         -- Sort descending and backward scan using IS_FIRST idiom
         Item_List.QUICK_SORT(L, Item_List.DESCENDING);
         Item_List.GOTO_LAST(L);
         loop
            It := Item_List.CURRENT_ELEMENT(L);
            Acc := (Acc + It.Val * 3) mod 100000007;
            exit when Item_List.IS_FIRST(L);
            Item_List.BACKUP(L);
         end loop;
      end loop;
      Item_List.INITIALIZE(L);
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
   Text_IO.Put("BENCH=ada_dlist MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Dlist;
