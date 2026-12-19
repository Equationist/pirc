-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark 01: Booch-Style Generic Containers
--   Exercises Ada 83 generic packages (bounded binary heap priority queue,
--   open-addressed hash map, and generic quicksort), constrained subtypes,
--   records, and array bounds checks.

with Text_IO;
with Calendar;

procedure Bench_Booch_Containers is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   package Task_Types is
      type Task_Rec is record
         Prio : Integer;
         Id   : Integer;
      end record;
      function Task_Less (L, R : Task_Rec) return Boolean;
   end Task_Types;

   -- Booch-style Generic Bounded Priority Queue (Min-Heap)
   generic
      type Item_Type is private;
      with function "<" (L, R : Item_Type) return Boolean is <>;
      Max_Size : Positive;
   package Generic_Bounded_Heap is
      subtype Count_Type is Natural range 0 .. Max_Size;
      type Item_Array is array (Positive range 1 .. Max_Size) of Item_Type;
      type Heap is record
         Data : Item_Array;
         Size : Count_Type := 0;
      end record;
      procedure Push (H : in out Heap; V : in Item_Type);
      procedure Pop  (H : in out Heap; V : out Item_Type);
   end Generic_Bounded_Heap;

   -- Booch-style Generic Open-Addressed Hash Map
   generic
      Table_Size : Positive; -- power of 2
   package Generic_Int_Map is
      subtype Slot_Index is Natural range 0 .. Table_Size - 1;
      type Slot_Rec is record
         Key  : Integer := 0;
         Val  : Integer := 0;
         Used : Boolean := False;
      end record;
      type Slot_Array is array (Slot_Index) of Slot_Rec;
      type Map is record
         Slots : Slot_Array;
      end record;
      procedure Clear (M : out Map);
      procedure Put   (M : in out Map; K, V : in Integer);
      function  Get   (M : in Map; K : in Integer) return Integer;
   end Generic_Int_Map;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   package body Task_Types is
      function Task_Less (L, R : Task_Rec) return Boolean is
      begin
         if L.Prio /= R.Prio then
            return L.Prio < R.Prio;
         end if;
         return L.Id < R.Id;
      end Task_Less;
   end Task_Types;

   package body Generic_Bounded_Heap is
      procedure Push (H : in out Heap; V : in Item_Type) is
         I, P : Positive;
      begin
         H.Size := H.Size + 1;
         I := H.Size;
         while I > 1 loop
            P := I / 2;
            exit when not (V < H.Data(P));
            H.Data(I) := H.Data(P);
            I := P;
         end loop;
         H.Data(I) := V;
      end Push;

      procedure Pop (H : in out Heap; V : out Item_Type) is
         Last : Item_Type;
         I, C : Positive;
      begin
         V := H.Data(1);
         Last := H.Data(H.Size);
         H.Size := H.Size - 1;
         if H.Size = 0 then
            return;
         end if;
         I := 1;
         loop
            C := I * 2;
            exit when C > H.Size;
            if C < H.Size and then H.Data(C + 1) < H.Data(C) then
               C := C + 1;
            end if;
            exit when not (H.Data(C) < Last);
            H.Data(I) := H.Data(C);
            I := C;
         end loop;
         H.Data(I) := Last;
      end Pop;
   end Generic_Bounded_Heap;

   package body Generic_Int_Map is
      procedure Clear (M : out Map) is
      begin
         for I in Slot_Index loop
            M.Slots(I).Used := False;
            M.Slots(I).Key  := 0;
            M.Slots(I).Val  := 0;
         end loop;
      end Clear;

      procedure Put (M : in out Map; K, V : in Integer) is
         Idx : Slot_Index := ((K * 265443) / 16) mod Table_Size;
      begin
         loop
            if not M.Slots(Idx).Used or else M.Slots(Idx).Key = K then
               M.Slots(Idx).Key  := K;
               M.Slots(Idx).Val  := V;
               M.Slots(Idx).Used := True;
               return;
            end if;
            if Idx = Table_Size - 1 then
               Idx := 0;
            else
               Idx := Idx + 1;
            end if;
         end loop;
      end Put;

      function Get (M : in Map; K : in Integer) return Integer is
         Idx : Slot_Index := ((K * 265443) / 16) mod Table_Size;
      begin
         loop
            if not M.Slots(Idx).Used then
               return -1;
            end if;
            if M.Slots(Idx).Key = K then
               return M.Slots(Idx).Val;
            end if;
            if Idx = Table_Size - 1 then
               Idx := 0;
            else
               Idx := Idx + 1;
            end if;
         end loop;
      end Get;
   end Generic_Int_Map;

   function Run_One return Integer is
      package Task_Heap is new Generic_Bounded_Heap(Task_Types.Task_Rec, Task_Types.Task_Less, 4096);
      package Fast_Map  is new Generic_Int_Map(8192);
      H    : Task_Heap.Heap;
      M    : Fast_Map.Map;
      Seed : Integer := 12345;
      Item : Task_Types.Task_Rec;
      Chk  : Integer := 0;
      K, V : Integer;
   begin
      for Round in 1 .. 25 loop
         H.Size := 0;
         Fast_Map.Clear(M);
         for I in 1 .. 3000 loop
            Seed := (Seed * 25173 + 13849) mod 65536;
            Item.Prio := Seed mod 10000;
            Item.Id   := I;
            Task_Heap.Push(H, Item);
            Fast_Map.Put(M, I, (Seed mod 997) + Round);
         end loop;
         for I in 1 .. 3000 loop
            Task_Heap.Pop(H, Item);
            K := Item.Id;
            V := Fast_Map.Get(M, K);
            Chk := (Chk + Item.Prio * 3 + V) mod 1000000007;
         end loop;
      end loop;
      return Chk;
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
   Text_IO.Put("BENCH=ada_booch MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Booch_Containers;
